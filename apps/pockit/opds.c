/*
 * opds.c: tus catálogos OPDS en el lector (Lectura → Libros → Catálogos).
 *
 * OPDS es el estándar de las bibliotecas en línea: un catálogo es un feed Atom con libros (entradas con
 * un enlace de adquisición) y secciones (entradas que llevan a otro feed). Pockit no inventa nada: lee el
 * catálogo como cualquier lector OPDS, con curl, y deja lo que bajas en Pockit/Biblioteca/<catálogo>/,
 * donde la biblioteca del lector lo encuentra.
 *
 * Los catálogos los pone la web (pockit.yous.dev → tu PocketBook → Conexiones) en
 * system/config/pockit/catalogos.json: {"catalogos":[{"name","url","user","pass","search"}]}.
 * El de tu cuenta de CrossPoint Sync es su /opds, con tu usuario y la clave (el MD5 de la contraseña).
 * La contraseña solo se manda al servidor del propio catálogo, nunca a otro (portadas, descargas fuera).
 */
#ifdef OPDS_TEST   /* pruebas en el Mac: tests/opds_test.c */
typedef void ibitmap;
#else
#include <inkview.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/stat.h>
#include "pockit.h"
#include "../../common/json.h"

#define CFG_DIR FLASHDIR "/system/config/pockit"
#define CATALOGS CFG_DIR "/catalogos.json"
#define COVERS CFG_DIR "/portadas-opds"
#define TMP_CFG "/tmp/pk-opds-curl.cfg"          /* lleva la contraseña: se borra en cuanto curl la lee */
#define TMP_FEED "/tmp/pk-opds-feed.xml"
#define MAX_FEED (4 * 1024 * 1024)

#define COVERS_DIR COVERS

/* ---------- Tus catálogos ---------- */

int opds_catalogs(OpdsCatalog *out, int max)
{
    FILE *f = fopen(CATALOGS, "rb");
    if (!f) return 0;
    char *s = malloc(65536);
    int len = s ? (int)fread(s, 1, 65535, f) : 0;
    fclose(f);
    if (!s) return 0;
    s[len] = 0;
    JTok t[1024];
    int n = json_parse(s, len, t, 1024), k = 0;
    int arr = n > 0 ? json_key(s, t, n, 0, "catalogos") : -1;
    if (arr >= 0 && t[arr].type == J_ARR)
        for (int i = 0; i < t[arr].size && k < max; i++) {
            int o = json_at(t, n, arr, i), v;
            if (o < 0) break;
            OpdsCatalog *c = &out[k];
            memset(c, 0, sizeof *c);
            if ((v = json_key(s, t, n, o, "name")) >= 0) json_str(s, &t[v], c->name, sizeof c->name);
            if ((v = json_key(s, t, n, o, "url")) >= 0) json_str(s, &t[v], c->url, sizeof c->url);
            if ((v = json_key(s, t, n, o, "user")) >= 0) json_str(s, &t[v], c->user, sizeof c->user);
            if ((v = json_key(s, t, n, o, "pass")) >= 0) json_str(s, &t[v], c->pass, sizeof c->pass);
            if ((v = json_key(s, t, n, o, "search")) >= 0) json_str(s, &t[v], c->search, sizeof c->search);
            if (c->url[0]) { if (!c->name[0]) snprintf(c->name, sizeof c->name, "%s", c->url); k++; }
        }
    free(s);
    return k;
}

/* ---------- Direcciones ---------- */

/* «https://a.b/c/d?e» → «https://a.b» */
static void origin(const char *url, char *out, size_t n)
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *e = p + strcspn(p, "/?#");
    snprintf(out, n, "%.*s", (int)(e - url), url);
}

/* href relativo a base, como un navegador */
void opds_resolve(const char *base, const char *href, char *out, size_t n)
{
    if (!href || !href[0]) { snprintf(out, n, "%s", base); return; }
    if (strstr(href, "://") && strcspn(href, ":") < strcspn(href, "/?#")) { snprintf(out, n, "%s", href); return; }
    if (!strncmp(href, "data:", 5)) { snprintf(out, n, "%s", href); return; }
    char o[600];
    origin(base, o, sizeof o);
    if (href[0] == '/' && href[1] == '/') { const char *s = strstr(base, "://"); snprintf(out, n, "%.*s:%s", s ? (int)(s - base) : 5, s ? base : "https", href); return; }
    if (href[0] == '/') { snprintf(out, n, "%s%s", o, href); return; }
    /* relativo a la carpeta de base (sin la consulta) */
    char dir[1200];
    size_t bl = strcspn(base, "?#");
    snprintf(dir, sizeof dir, "%.*s", (int)bl, base);
    if (href[0] == '?') { snprintf(out, n, "%s%s", dir, href); return; }
    char *slash = strrchr(dir, '/');
    if (slash && slash - dir >= (long)strlen(o)) slash[1] = 0; else snprintf(dir, sizeof dir, "%s/", o);
    while (!strncmp(href, "./", 2)) href += 2;
    while (!strncmp(href, "../", 3)) {
        href += 3;
        size_t l = strlen(dir);
        if (l > strlen(o) + 1) { dir[l - 1] = 0; char *s = strrchr(dir, '/'); if (s && s - dir >= (long)strlen(o)) s[1] = 0; }
    }
    snprintf(out, n, "%s%s", dir, href);
}

static int same_origin(const char *a, const char *b)
{
    char x[600], y[600];
    origin(a, x, sizeof x);
    origin(b, y, sizeof y);
    return !strcasecmp(x, y);
}

/* ---------- HTTP (curl) ----------
 * Todo va en un archivo de configuración de curl, no en la línea de órdenes: así ni la dirección ni la
 * contraseña pasan por la shell ni se ven en la lista de procesos. */
static void cfg_str(FILE *f, const char *key, const char *v)
{
    fprintf(f, "%s = \"", key);
    for (; *v; v++) { if (*v == '"' || *v == '\\') fputc('\\', f); if (*v != '\n' && *v != '\r') fputc(*v, f); }
    fprintf(f, "\"\n");
}

/* Devuelve el código HTTP (o -<código de curl>) y, en final, la dirección tras las redirecciones */
static int http_get(const OpdsCatalog *c, const char *url, const char *to, char *final, size_t fn)
{
    FILE *f = fopen(TMP_CFG, "w");
    if (!f) return -1;
    chmod(TMP_CFG, 0600);
    cfg_str(f, "url", url);
    cfg_str(f, "output", to);
    cfg_str(f, "user-agent", "Pockit/" POCKIT_VERSION " (PocketBook; OPDS)");
    fprintf(f, "silent\nlocation\nconnect-timeout = 15\nmax-time = 120\nmax-filesize = 209715200\n");
    fprintf(f, "proto = \"=http,https\"\nproto-redir = \"=http,https\"\n");   /* nada de file:// ni otros: solo la web */
    cfg_str(f, "header", "Accept: application/atom+xml, application/xml;q=0.9, */*;q=0.5");
    if (c && (c->user[0] || c->pass[0]) && same_origin(c->url, url)) {
        char up[400];
        snprintf(up, sizeof up, "%s:%s", c->user, c->pass);
        cfg_str(f, "user", up);
    }
    cfg_str(f, "write-out", "%{http_code} %{url_effective}");
    fclose(f);
    FILE *p = popen("curl -K " TMP_CFG " 2>/dev/null; echo \" $?\"", "r");
    char line[1600] = "";
    if (p) { if (!fgets(line, sizeof line, p)) line[0] = 0; pclose(p); }
    remove(TMP_CFG);
    int code = 0, rc = 0;
    char eff[1300] = "";
    /* «200 https://… 0» o, si curl no llegó a hablar con nadie, «000  6» */
    char *last = strrchr(line, ' ');
    if (last) rc = atoi(last + 1);
    code = atoi(line);
    if (sscanf(line, "%*d %1299s", eff) != 1 || !strstr(eff, "://")) eff[0] = 0;
    if (final) snprintf(final, fn, "%s", eff[0] ? eff : url);
    if (!code && rc) return -rc;
    return code;
}

static void net_error(int code, char *err, size_t n)
{
    if (code == -6 || code == -7 || code == -28) snprintf(err, n, "%s", T("No hay conexión con el catálogo."));
    else if (code == 401 || code == 403) snprintf(err, n, "%s", T("El catálogo no acepta el usuario o la contraseña. Vuelve a pasarlo desde la web."));
    else if (code == 404) snprintf(err, n, "%s", T("El catálogo dice que eso no está, o que aún no hay nada nuevo."));
    else if (code < 0) snprintf(err, n, T("No se pudo hablar con el catálogo (error %d de curl)."), -code);
    else snprintf(err, n, T("El catálogo respondió con un error (%d)."), code);
}

int opds_online(int may_ask)
{
#ifdef OPDS_TEST
    (void)may_ask;
    return 1;
#else
    if (QueryNetwork() & NET_CONNECTED) return 1;
    return may_ask && (NetConnect2(NULL, true) == 0 || (QueryNetwork() & NET_CONNECTED));
#endif
}

/* ---------- Atom ---------- */

/* desescapa entidades XML en su sitio y quita etiquetas (los resúmenes a veces llevan HTML) */
static void xml_text(char *s)
{
    char *o = s;
    int tag = 0;
    for (char *p = s; *p; p++) {
        if (!strncmp(p, "<![CDATA[", 9)) { p += 8; continue; }
        if (!strncmp(p, "]]>", 3)) { p += 2; continue; }
        if (*p == '<') { tag = 1; continue; }
        if (tag) { if (*p == '>') { tag = 0; *o++ = ' '; } continue; }
        if (*p == '&') {
            unsigned cp = 0; int len = 0;
            if (!strncmp(p, "&amp;", 5)) cp = '&', len = 5;
            else if (!strncmp(p, "&lt;", 4)) cp = '<', len = 4;
            else if (!strncmp(p, "&gt;", 4)) cp = '>', len = 4;
            else if (!strncmp(p, "&quot;", 6)) cp = '"', len = 6;
            else if (!strncmp(p, "&apos;", 6)) cp = '\'', len = 6;
            else if (!strncmp(p, "&nbsp;", 6)) cp = ' ', len = 6;
            else if (p[1] == '#') {
                char *e;
                cp = p[2] == 'x' || p[2] == 'X' ? strtoul(p + 3, &e, 16) : strtoul(p + 2, &e, 10);
                len = *e == ';' ? (int)(e - p) + 1 : 0;
            }
            if (len) {
                if (cp < 0x80) *o++ = cp;
                else if (cp < 0x800) { *o++ = 0xC0 | cp >> 6; *o++ = 0x80 | (cp & 63); }
                else if (cp < 0x10000) { *o++ = 0xE0 | cp >> 12; *o++ = 0x80 | (cp >> 6 & 63); *o++ = 0x80 | (cp & 63); }
                else { *o++ = 0xF0 | cp >> 18; *o++ = 0x80 | (cp >> 12 & 63); *o++ = 0x80 | (cp >> 6 & 63); *o++ = 0x80 | (cp & 63); }
                p += len - 1;
                continue;
            }
        }
        *o++ = *p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p;
    }
    *o = 0;
    /* espacios de más */
    char *r = s, *w = s;
    int sp = 1;
    for (; *r; r++) { if (*r == ' ') { if (!sp) *w++ = ' '; sp = 1; } else { *w++ = *r; sp = 0; } }
    if (w > s && w[-1] == ' ') w--;
    *w = 0;
}

/* <tag ...>texto</tag> dentro de [p, end): el primero; sin prefijo de espacio de nombres o con él */
static int element(const char *p, const char *end, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    for (const char *q = p; q < end && (q = memchr(q, '<', end - q)); q++) {
        const char *nm = q + 1;
        const char *colon = memchr(nm, ':', 12 < end - nm ? 12 : end - nm), *gt;
        if (colon && colon < nm + strcspn(nm, " >/")) nm = colon + 1;
        if (strncmp(nm, name, nl) || !strchr(" >/\t\r\n", nm[nl])) continue;
        gt = memchr(nm, '>', end - nm);
        if (!gt) return 0;
        if (gt[-1] == '/') { if (out && n) out[0] = 0; return 1; }
        const char *close = gt + 1;
        for (;;) {
            close = memchr(close, '<', end - close);
            if (!close || close + 1 >= end) return 0;
            if (close[1] == '/') {
                const char *cn = close + 2, *cc = memchr(cn, ':', 12 < end - cn ? 12 : end - cn);
                if (cc && cc < cn + strcspn(cn, ">")) cn = cc + 1;
                if (!strncmp(cn, name, nl) && cn[nl] == '>') break;
            }
            close++;
        }
        if (out) {   /* si no cabe, se corta en un espacio y con «…» */
            size_t l = close - gt - 1, cut = l >= n;
            if (cut) l = n - 1;
            memcpy(out, gt + 1, l);
            out[l] = 0;
            xml_text(out);
            if (cut) {
                char *sp = strrchr(out, ' ');
                if (sp && sp - out > (long)n / 2 && (size_t)(sp - out) + 4 < n) strcpy(sp, "…");
            }
        }
        return 1;
    }
    return 0;
}

/* el valor de un atributo dentro de una etiqueta [tag, gt) */
static int attr(const char *tag, const char *gt, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    for (const char *q = tag; q < gt; q++) {
        if ((q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\n' || q[-1] == '\r') && !strncmp(q, name, nl) && q[nl] == '=') {
            char quote = q[nl + 1];
            if (quote != '"' && quote != '\'') return 0;
            const char *v = q + nl + 2, *e = memchr(v, quote, gt - v);
            if (!e) return 0;
            size_t l = e - v < (long)n - 1 ? (size_t)(e - v) : n - 1;
            memcpy(out, v, l);
            out[l] = 0;
            xml_text(out);
            return 1;
        }
    }
    out[0] = 0;
    return 0;
}

typedef struct { char rel[120], type[120], href[1100]; long length; } Link;

static int links(const char *p, const char *end, Link *out, int max)
{
    int k = 0;
    for (const char *q = p; q < end && k < max && (q = memchr(q, '<', end - q)); q++) {
        const char *nm = q + 1;
        if (!strncmp(nm, "atom:", 5)) nm += 5;
        if (strncmp(nm, "link", 4) || !strchr(" \t\r\n/", nm[4])) continue;
        const char *gt = memchr(nm, '>', end - nm);
        if (!gt) break;
        attr(nm, gt, "rel", out[k].rel, sizeof out[k].rel);
        attr(nm, gt, "type", out[k].type, sizeof out[k].type);
        char len[24];
        out[k].length = attr(nm, gt, "length", len, sizeof len) ? atol(len) : 0;
        if (attr(nm, gt, "href", out[k].href, sizeof out[k].href)) k++;
        q = gt;
    }
    return k;
}

static const char *LANGS[] = { " (Spanish)", " (English)", " (French)", " (German)", " (Italian)", " (Portuguese)", " (Latin)", " (Catalan)", " (Galician)", " (Basque)", NULL };

static void parse_entry(const char *p, const char *end, const char *base, OpdsEntry *e)
{
    memset(e, 0, sizeof *e);
    element(p, end, "title", e->title, sizeof e->title);
    for (int i = 0; LANGS[i]; i++) { char *l; while ((l = strstr(e->title, LANGS[i]))) memmove(l, l + strlen(LANGS[i]), strlen(l + strlen(LANGS[i])) + 1); }
    /* autores: <author><name>…</name></author>, uno o varios */
    for (const char *q = p; q < end; ) {
        const char *a = strstr(q, "<author");
        if (!a || a >= end) break;
        const char *ae = strstr(a, "</author>");
        if (!ae || ae > end) break;
        char name[200];
        if (element(a, ae, "name", name, sizeof name) && name[0]) {
            if (e->author[0]) strncat(e->author, ", ", sizeof e->author - strlen(e->author) - 1);
            strncat(e->author, name, sizeof e->author - strlen(e->author) - 1);
        }
        q = ae + 9;
    }
    if (!element(p, end, "summary", e->summary, sizeof e->summary) || !e->summary[0]) element(p, end, "content", e->summary, sizeof e->summary);
    char *sm = strstr(e->summary, "Summary:");   /* Gutenberg pone antes la edición y los créditos */
    if (sm) memmove(e->summary, sm + 9, strlen(sm + 9) + 1);
    Link ls[24];
    int nl = links(p, end, ls, 24), best = -1, best_score = 0, img = -1, thumb = -1;
    for (int i = 0; i < nl; i++) {
        Link *l = &ls[i];
        if (!strncmp(l->rel, "http://opds-spec.org/acquisition", 32)) {
            /* un ePub; si no hay, un formato que lee el PocketBook; si no, el que haya. De los iguales, el más
             * completo (el mayor: el que trae las imágenes) */
            int score = strstr(l->type, "epub") ? 3 : (strstr(l->type, "pdf") || strstr(l->type, "cbz") || strstr(l->type, "fb2") || strstr(l->type, "mobi") || strstr(l->type, "djvu") || strstr(l->type, "text/plain")) ? 2 : 1;
            if (score > best_score || (score == best_score && l->length > ls[best].length)) best = i, best_score = score;
        } else if (!strcmp(l->rel, "http://opds-spec.org/image") || !strcmp(l->rel, "http://opds-spec.org/cover")) img = i;
        else if (!strcmp(l->rel, "http://opds-spec.org/image/thumbnail") || !strcmp(l->rel, "http://opds-spec.org/thumbnail")) thumb = i;
    }
    if (best >= 0) { opds_resolve(base, ls[best].href, e->download, sizeof e->download); snprintf(e->type, sizeof e->type, "%s", ls[best].type); e->length = ls[best].length; }
    e->pub = img >= 0 || thumb >= 0 || best >= 0;
    /* la miniatura pesa menos y en una tinta electrónica no se nota; los iconos genéricos (data:) no valen */
    int c = thumb >= 0 && strncmp(ls[thumb].href, "data:", 5) ? thumb : img >= 0 && strncmp(ls[img].href, "data:", 5) ? img : -1;
    if (c >= 0) opds_resolve(base, ls[c].href, e->cover, sizeof e->cover);
    if (best < 0)
        for (int i = 0; i < nl; i++)
            if (strstr(ls[i].type, "atom+xml") || !strcmp(ls[i].rel, "subsection") || strstr(ls[i].rel, "opds-spec.org/sort") || !strcmp(ls[i].rel, "alternate")) {
                if (!strcmp(ls[i].rel, "alternate") && !strstr(ls[i].type, "atom")) continue;
                opds_resolve(base, ls[i].href, e->nav, sizeof e->nav);
                break;
            }
    /* una entrada sin archivo cuyo texto es una frase («Our most popular books.») es una sección */
    size_t sl = strlen(e->summary);
    if (!e->download[0] && sl > 1 && e->summary[sl - 1] == '.' && !e->author[0]) e->pub = 0;
    /* sin autor, algunos (Gutenberg) lo ponen como texto de la entrada */
    if (!e->author[0] && e->pub && strlen(e->summary) < 70 && !strstr(e->summary, "downloads")) snprintf(e->author, sizeof e->author, "%s", e->summary);
}

int opds_parse(const char *xml, long len, const char *base, OpdsFeed *f)
{
    const char *end = xml + len;
    const char *feed = strstr(xml, "<feed");
    if (!feed) feed = strstr(xml, "<atom:feed");
    if (!feed) return 0;
    const char *first = strstr(feed, "<entry");
    const char *head_end = first ? first : end;
    element(feed, head_end, "title", f->title, sizeof f->title);
    Link ls[32];
    int nl = links(feed, head_end, ls, 32);
    for (int i = 0; i < nl; i++) {
        if (!strcmp(ls[i].rel, "next")) opds_resolve(base, ls[i].href, f->next, sizeof f->next);
        else if (!strcmp(ls[i].rel, "search") && !f->search[0]) {
            opds_resolve(base, ls[i].href, f->search, sizeof f->search);
            f->search_is_template = strstr(ls[i].type, "atom") != NULL;
        }
    }
    for (const char *q = first; q && q < end; ) {
        const char *e = strstr(q, "</entry>");
        if (!e) break;
        if (f->n == f->cap) {
            int cap = f->cap ? f->cap * 2 : 32;
            OpdsEntry *ne = realloc(f->e, cap * sizeof *ne);
            if (!ne) break;
            f->e = ne; f->cap = cap;
        }
        parse_entry(q, e, base, &f->e[f->n]);
        if (f->e[f->n].title[0] && (f->e[f->n].download[0] || f->e[f->n].nav[0])) f->n++;
        q = strstr(e, "<entry");
        if (!q) q = strstr(e, "<atom:entry");
    }
    return 1;
}

void opds_free(OpdsFeed *f) { free(f->e); memset(f, 0, sizeof *f); }

static char *slurp(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    if (n < 0 || n > MAX_FEED) { fclose(f); return NULL; }
    char *s = malloc(n + 1);
    if (s && fread(s, 1, n, f) != (size_t)n) { free(s); s = NULL; }
    fclose(f);
    if (s) { s[n] = 0; *len = n; }
    return s;
}

/* Lee un feed y añade sus entradas a f (vacío o con las de páginas anteriores) */
int opds_fetch(const OpdsCatalog *c, const char *url, OpdsFeed *f, char *err, size_t n)
{
    char final[1300];
    int code = http_get(c, url, TMP_FEED, final, sizeof final);
    if (code != 200) { remove(TMP_FEED); net_error(code, err, n); return 0; }
    long len = 0;
    char *xml = slurp(TMP_FEED, &len);
    remove(TMP_FEED);
    f->next[0] = 0;
    if (!xml || !opds_parse(xml, len, final, f)) { free(xml); snprintf(err, n, "%s", T("Esa dirección no es un catálogo OPDS.")); return 0; }
    free(xml);
    return 1;
}

/* La dirección de una búsqueda: plantilla OpenSearch del feed (o la que dejó la web) con lo buscado */
int opds_search_url(const OpdsCatalog *c, const OpdsFeed *f, const char *q, char *out, size_t n)
{
    char tpl[1300] = "";
    if (f && f->search[0]) {
        if (f->search_is_template) snprintf(tpl, sizeof tpl, "%s", f->search);
        else {   /* una descripción OpenSearch: su plantilla Atom */
            char final[1300];
            if (http_get(c, f->search, TMP_FEED, final, sizeof final) == 200) {
                long len = 0;
                char *x = slurp(TMP_FEED, &len);
                for (const char *u = x; u && (u = strstr(u, "<Url")); u++) {
                    const char *gt = strchr(u, '>');
                    char type[120], t[1100];
                    if (!gt) break;
                    attr(u + 1, gt, "type", type, sizeof type);
                    if (attr(u + 1, gt, "template", t, sizeof t) && (strstr(type, "atom") || !tpl[0])) opds_resolve(final, t, tpl, sizeof tpl);
                }
                free(x);
            }
            remove(TMP_FEED);
        }
    }
    if (!tpl[0] && c->search[0]) snprintf(tpl, sizeof tpl, "%s", c->search);
    char *at = strstr(tpl, "{searchTerms}");
    if (!at) return 0;
    char enc[600] = "";
    for (const unsigned char *p = (const unsigned char *)q; *p && strlen(enc) < sizeof enc - 4; p++) {
        if (isalnum(*p) || strchr("-_.~", *p)) { size_t l = strlen(enc); enc[l] = *p; enc[l + 1] = 0; }
        else if (*p == ' ') strcat(enc, "+");
        else { char h[4]; snprintf(h, sizeof h, "%%%02X", *p); strcat(enc, h); }
    }
    *at = 0;
    char rest[1300];
    snprintf(rest, sizeof rest, "%s", at + 13);
    /* los demás parámetros opcionales de OpenSearch ({startPage?}…), vacíos */
    char *o;
    while ((o = strchr(rest, '{')) && strchr(o, '}')) memmove(o, strchr(o, '}') + 1, strlen(strchr(o, '}') + 1) + 1);
    snprintf(out, n, "%s%s%s", tpl, enc, rest);
    return 1;
}

/* En la página de un libro (una entrada que llevaba a ella), la que bajar: un ePub, y el más completo */
int opds_best(const OpdsFeed *f, const char *title)
{
    int best = -1;
    for (int i = 0; i < f->n; i++) {
        const OpdsEntry *e = &f->e[i];
        if (!e->download[0]) continue;
        int epub = strstr(e->type, "epub") != NULL;
        if (best < 0) { best = i; continue; }
        int bepub = strstr(f->e[best].type, "epub") != NULL;
        if (epub > bepub || (epub == bepub && e->length > f->e[best].length)) best = i;
    }
    (void)title;
    return best;
}

/* Una entrada de libro sin archivo (Gutenberg en sus listas): se lee su página y se completa con el
 * archivo que bajar, la portada y lo que falte. Una vez. */
void opds_resolve_entry(const OpdsCatalog *c, OpdsEntry *e)
{
    if (e->resolved) return;
    e->resolved = 1;
    if (e->download[0] || !e->nav[0] || !e->pub) return;
    OpdsFeed b = { 0 };
    char err[200];
    if (opds_fetch(c, e->nav, &b, err, sizeof err)) {
        int k = opds_best(&b, e->title);
        if (k >= 0) {
            OpdsEntry *x = &b.e[k];
            snprintf(e->download, sizeof e->download, "%s", x->download);
            snprintf(e->type, sizeof e->type, "%s", x->type);
            e->length = x->length;
            if (!e->cover[0]) snprintf(e->cover, sizeof e->cover, "%s", x->cover);
            if (!e->author[0]) snprintf(e->author, sizeof e->author, "%s", x->author);
            if (strlen(x->summary) > strlen(e->summary)) snprintf(e->summary, sizeof e->summary, "%s", x->summary);
        }
        if (!e->cover[0]) for (int i = 0; i < b.n; i++) if (b.e[i].cover[0]) { snprintf(e->cover, sizeof e->cover, "%s", b.e[i].cover); break; }
    }
    opds_free(&b);
}

/* ---------- Portadas ---------- */

static unsigned long hash(const char *s) { unsigned long h = 5381; while (*s) h = h * 33 ^ (unsigned char)*s++; return h; }

/* ¿Ya está guardada? (sin red) */
int opds_cover_local(const char *url, char *path, size_t n)
{
    if (!url[0] || !strncmp(url, "data:", 5)) return 0;
    snprintf(path, n, COVERS_DIR "/%08lx.img", hash(url));
    struct stat sb;
    return !stat(path, &sb) && sb.st_size > 0;
}

/* La baja una vez y la guarda; devuelve la ruta local (o 0) */
int opds_cover(const OpdsCatalog *c, const char *url, char *path, size_t n)
{
    if (!url[0] || !strncmp(url, "data:", 5)) return 0;
    mkdir(CFG_DIR, 0755);
    mkdir(COVERS_DIR, 0755);
    snprintf(path, n, COVERS_DIR "/%08lx.img", hash(url));
    struct stat sb;
    if (!stat(path, &sb) && sb.st_size > 0) return 1;
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (http_get(c, url, tmp, NULL, 0) != 200) { remove(tmp); return 0; }
    return !rename(tmp, path);
}

/* Al abrir Pockit: que las portadas guardadas no crezcan sin fin (más de 300, fuera todas) */
void opds_tidy(void)
{
    char cmd[200];
    snprintf(cmd, sizeof cmd, "[ $(ls " COVERS_DIR " 2>/dev/null | wc -l) -gt 300 ] && rm -f " COVERS_DIR "/*");
    if (system(cmd)) {}
}

/* ---------- Bajar un libro ---------- */

static void safe_name(const char *s, char *out, size_t n)
{
    size_t k = 0;
    for (; *s && k + 1 < n; s++) out[k++] = strchr("/\\:*?\"<>|", *s) ? '_' : *s;
    out[k] = 0;
    while (k && (out[k - 1] == ' ' || out[k - 1] == '.')) out[--k] = 0;
}

static const char *ext_of(const OpdsEntry *e)
{
    if (strstr(e->type, "epub")) return "epub";
    if (strstr(e->type, "pdf")) return "pdf";
    if (strstr(e->type, "fb2")) return "fb2";
    if (strstr(e->type, "mobi")) return "mobi";
    if (strstr(e->type, "cbz")) return "cbz";
    if (strstr(e->type, "djvu")) return "djvu";
    if (strstr(e->type, "text/plain")) return "txt";
    const char *d = e->download + strcspn(e->download, "?#");
    const char *dot = NULL;
    for (const char *p = e->download; p < d; p++) if (*p == '.') dot = p; else if (*p == '/') dot = NULL;
    static char x[8];
    if (dot && d - dot <= 6) { snprintf(x, sizeof x, "%.*s", (int)(d - dot - 1), dot + 1); return x; }
    return "epub";
}

/* Dónde queda un libro: Pockit/Biblioteca/<catálogo>/<título - autor>.<ext>. Devuelve 1 si ya está. */
int opds_path(const OpdsCatalog *c, const OpdsEntry *e, char *path, size_t pn)
{
    char cat[200], name[400];
    safe_name(c->name, cat, sizeof cat);
    char author[120] = "";
    if (e->author[0]) snprintf(author, sizeof author, "%.*s", (int)strcspn(e->author, ",;"), e->author);
    char base[340];
    snprintf(base, sizeof base, "%.200s%s%.100s", e->title, author[0] ? " - " : "", author);
    safe_name(base, name, sizeof name);
    snprintf(path, pn, FLASHDIR "/Pockit/Biblioteca/%s/%s.%s", cat, name, ext_of(e));
    return access(path, F_OK) == 0;
}

int opds_download(const OpdsCatalog *c, const OpdsEntry *e, char *path, size_t pn, char *err, size_t n)
{
    opds_path(c, e, path, pn);
    char dir[1100], tmp[1200];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    mkdir(FLASHDIR "/Pockit", 0755);
    mkdir(FLASHDIR "/Pockit/Biblioteca", 0755);
    mkdir(dir, 0755);
    snprintf(tmp, sizeof tmp, "%s/.pockit-bajando.tmp", dir);
    int code = http_get(c, e->download, tmp, NULL, 0);
    struct stat sb;
    if (code != 200 || stat(tmp, &sb) || sb.st_size < 64) { remove(tmp); net_error(code == 200 ? 0 : code, err, n); return 0; }
    if (rename(tmp, path)) { remove(tmp); snprintf(err, n, "%s", T("No se pudo guardar el libro en el lector.")); return 0; }
    return 1;
}
