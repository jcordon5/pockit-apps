/*
 * posicion.h: traduce la posición de lectura entre el lector de PocketBook y los
 * minilectores abiertos (CrossPoint, KOReader) que sincronizan con el protocolo kosync.
 *
 *  - PocketBook guarda un EPUB CFI:  pbr:/webkit?##epubcfi(/6/16!/4/2/2/1:30)
 *      /6/16!  → el 8.º capítulo del spine (16 / 2)
 *      /4/2/2  → hijos que son elementos, contados de 2 en 2 (el 2.º elemento es /4)
 *      /1:30   → el texto antes del primer elemento hijo, carácter 30 (UTF-16)
 *  - kosync guarda un XPointer:  /body/DocFragment[8]/body/section[1]/h1[1]/text()[1].30
 *      p[3]        → el 3.er <p> entre sus hermanos <p>
 *      text()[1].30 → el 1.er trozo de texto del elemento, carácter 30 (código Unicode)
 *
 * Los dos señalan el mismo sitio del mismo XHTML, así que se traduce leyendo el capítulo
 * y recorriendo su árbol. Los trozos de texto se cuentan como CrossPoint
 * (lib/KOReaderSync/ChapterXPathResolver.cpp): cada etiqueta o comentario empieza uno
 * nuevo y solo cuentan los que tienen algún carácter.
 */
#ifndef POSICION_H
#define POSICION_H

#include "epub.h"

typedef struct {
    int parent;        /* -1 en la raíz (html) */
    int text;          /* 1 = trozo de texto, 0 = elemento */
    char name[24];     /* sin prefijo de espacio de nombres, en minúsculas */
    int elem_pos;      /* elemento: posición entre los hermanos que son elementos (1, 2…) */
    int same_idx;      /* elemento: posición entre los hermanos con su mismo nombre */
    int text_idx;      /* texto: posición entre los trozos de texto de su padre */
    int elems_before;  /* texto: cuántos hermanos elemento tiene delante */
    int blank;         /* texto: solo espacios */
    const char *src;   /* texto: dónde empieza en el XHTML */
    long srclen;
} PoNode;

typedef struct { PoNode *n; int count, cap; } PoTree;

static int po_add(PoTree *t, PoNode *nd)
{
    if (t->count == t->cap) { t->cap = t->cap ? t->cap * 2 : 512; t->n = realloc(t->n, t->cap * sizeof *t->n); }
    t->n[t->count] = *nd;
    return t->count++;
}

/* Un carácter del XHTML tal cual o una entidad (&amp; &#233; &#x1F600;): cuántos bytes ocupa
 * en el fuente y su código Unicode. */
static int po_char(const char *s, const char *end, unsigned *cp)
{
    if (*s == '&') {
        const char *sc = memchr(s, ';', end - s < 12 ? end - s : 12);
        if (sc) {
            if (s[1] == '#') *cp = (unsigned)(s[2] == 'x' || s[2] == 'X' ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10));
            else *cp = 0x20;   /* &nbsp; &amp;…: un carácter del plano básico */
            return (int)(sc - s + 1);
        }
    }
    unsigned char c = (unsigned char)*s;
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (s + n > end) n = 1;
    *cp = n == 1 ? c : n == 2 ? (c & 31) << 6 | (s[1] & 63) : n == 3 ? (c & 15) << 12 | (s[1] & 63) << 6 | (s[2] & 63)
                                          : (c & 7) << 18 | (s[1] & 63) << 12 | (s[2] & 63) << 6 | (s[3] & 63);
    return n;
}

static void po_tagname(const char *p, char *out, size_t n)
{
    size_t l = 0;
    const char *s = p;
    while (*p && !isspace((unsigned char)*p) && *p != '>' && *p != '/' && *p != '[') { if (*p == ':') { s = p + 1; } p++; }
    for (; s < p && l < n - 1; s++) out[l++] = (char)tolower((unsigned char)*s);
    out[l] = 0;
}

/* Árbol del XHTML desde <html>. Devuelve 0 si fue bien. */
static int po_parse(const char *x, PoTree *t)
{
    memset(t, 0, sizeof *t);
    int stack[256], depth = -1, pending = 1;
    int elems[256] = { 0 }, texts[256] = { 0 };
    const char *p = x;
    while (*p) {
        if (*p == '<') {
            if (!strncmp(p, "<!--", 4)) { const char *e = strstr(p, "-->"); pending = 1; p = e ? e + 3 : p + strlen(p); continue; }
            if (!strncmp(p, "<![CDATA[", 9)) { const char *e = strstr(p, "]]>"); p = e ? e + 3 : p + strlen(p); continue; }
            if (p[1] == '?' || p[1] == '!') { const char *e = strchr(p, '>'); pending = 1; p = e ? e + 1 : p + strlen(p); continue; }
            const char *e = strchr(p, '>');
            if (!e) break;
            if (p[1] == '/') {   /* cierre */
                if (depth >= 0) depth--;
                pending = 1;
                p = e + 1;
                continue;
            }
            PoNode nd = { 0 };
            po_tagname(p + 1, nd.name, sizeof nd.name);
            nd.parent = depth >= 0 ? stack[depth] : -1;
            if (depth >= 0 || !strcmp(nd.name, "html")) {
                if (depth >= 0) {
                    nd.elem_pos = ++elems[depth];
                    int same = 0;
                    for (int i = t->count - 1; i > nd.parent; i--)
                        if (t->n[i].parent == nd.parent && !t->n[i].text && !strcmp(t->n[i].name, nd.name)) same++;
                    nd.same_idx = same + 1;
                } else nd.elem_pos = nd.same_idx = 1;
                int id = po_add(t, &nd);
                if (e[-1] != '/' && depth < 255) { stack[++depth] = id; elems[depth] = texts[depth] = 0; }
            }
            pending = 1;
            p = e + 1;
            continue;
        }
        /* texto hasta la siguiente etiqueta */
        const char *s = p;
        while (*p && *p != '<') p++;
        if (depth < 0) continue;
        int blank = 1;
        for (const char *q = s; q < p; q++) if (!isspace((unsigned char)*q)) { blank = 0; break; }
        if (pending) {
            PoNode nd = { 0 };
            nd.text = 1;
            nd.parent = stack[depth];
            nd.text_idx = ++texts[depth];
            nd.elems_before = elems[depth];
            nd.blank = blank;
            nd.src = s;
            nd.srclen = p - s;
            po_add(t, &nd);
            pending = 0;
        } else {   /* sigue el mismo trozo (tras <![CDATA[…]]>) */
            PoNode *last = &t->n[t->count - 1];
            last->srclen = p - last->src;
            if (!blank) last->blank = 0;
        }
    }
    return t->count ? 0 : -1;
}

static int po_child_elem(const PoTree *t, int parent, const char *name, int same, int pos)
{
    for (int i = parent + 1; i < t->count; i++) {
        const PoNode *n = &t->n[i];
        if (n->parent != parent || n->text) continue;
        if (name && !strcmp(n->name, name) && n->same_idx == same) return i;
        if (!name && n->elem_pos == pos) return i;
    }
    return -1;
}

/* De carácter (código Unicode) a unidades UTF-16 dentro de un trozo de texto, y al revés. */
static long po_cp_to_u16(const PoNode *n, long cp)
{
    long u = 0;
    const char *s = n->src, *end = n->src + n->srclen;
    for (long i = 0; i < cp && s < end; i++) { unsigned c; s += po_char(s, end, &c); u += c > 0xFFFF ? 2 : 1; }
    return u;
}
static long po_u16_to_cp(const PoNode *n, long u16)
{
    long cp = 0, u = 0;
    const char *s = n->src, *end = n->src + n->srclen;
    while (u < u16 && s < end) { unsigned c; s += po_char(s, end, &c); u += c > 0xFFFF ? 2 : 1; cp++; }
    return cp;
}

/* ---------- capítulos del EPUB ---------- */
/* Nombre dentro del zip del capítulo `k` del spine (desde 1). */
static int po_spine_entry(EpZip *z, int k, char *out, size_t n)
{
    char *cont = ep_zip_read(z, "META-INF/container.xml", NULL), opf[400] = "";
    if (cont) { const char *r = strstr(cont, "<rootfile "); if (r) ep_attr(r, strchr(r, '>'), "full-path", opf, sizeof opf); free(cont); }
    char *o = opf[0] ? ep_zip_read(z, opf, NULL) : NULL;
    if (!o) return -1;
    char dir[400] = "", idref[120] = "";
    const char *slash = strrchr(opf, '/');
    if (slash) snprintf(dir, sizeof dir, "%.*s", (int)(slash - opf + 1), opf);
    int i = 0;
    for (const char *p = o; (p = strstr(p, "<itemref")) || (p = NULL); p++) {
        if (p[8] != ' ' && p[8] != '\t' && p[8] != '\n' && p[8] != '\r') continue;
        if (++i == k) { const char *e = strchr(p, '>'); if (e) ep_attr(p, e, "idref", idref, sizeof idref); break; }
    }
    int ok = -1;
    if (idref[0]) {
        for (const char *p = o; (p = strstr(p, "<item")); p++) {
            const char *e = strchr(p, '>');
            if (!e) break;
            char id[120], href[300];
            if (ep_attr(p, e, "id", id, sizeof id) && !strcmp(id, idref) && ep_attr(p, e, "href", href, sizeof href)) {
                ep_urldecode(href);
                ep_join(dir, href, out, n);
                ok = 0;
                break;
            }
        }
    }
    free(o);
    return ok;
}

static char *po_chapter(const char *epub, int k)
{
    EpZip z;
    if (ep_zip_open(&z, epub)) return NULL;
    char name[400];
    char *x = po_spine_entry(&z, k, name, sizeof name) ? NULL : ep_zip_read(&z, name, NULL);
    ep_zip_close(&z);
    return x;
}

/* ---------- XPointer → CFI ---------- */
/* xp: /body/DocFragment[8]/body/section[1]/p[3]/text()[1].30 · out: pbr:/webkit?##epubcfi(…) */
static int po_xpath_to_cfi(const char *epub, const char *xp, char *out, size_t n)
{
    const char *df = strstr(xp, "DocFragment[");
    if (!df) return -1;
    int k = atoi(df + 12);
    const char *p = strstr(df, "]/body");
    if (k < 1 || !p) return -1;
    p += 6;
    char *x = po_chapter(epub, k);
    if (!x) return -1;
    PoTree t;
    if (po_parse(x, &t)) { free(x); return -1; }
    char cfi[512];
    int cur = po_child_elem(&t, 0, "body", 1, 0), l = snprintf(cfi, sizeof cfi, "/6/%d!", 2 * k);
    int ok = cur >= 0;
    if (ok) l += snprintf(cfi + l, sizeof cfi - l, "/%d", 2 * t.n[cur].elem_pos);
    while (ok && *p == '/') {
        p++;
        if (!strncmp(p, "text()", 6)) {
            p += 6;
            int ti = 1;
            if (*p == '[') { ti = atoi(p + 1); p = strchr(p, ']'); p = p ? p + 1 : ""; }
            long off = *p == '.' ? atol(p + 1) : 0;
            int tn = -1;
            for (int i = cur + 1; i < t.count; i++) if (t.n[i].parent == cur && t.n[i].text && t.n[i].text_idx == ti) { tn = i; break; }
            if (tn >= 0) l += snprintf(cfi + l, sizeof cfi - l, "/%d:%ld", 2 * t.n[tn].elems_before + 1, po_cp_to_u16(&t.n[tn], off));
            else l += snprintf(cfi + l, sizeof cfi - l, "/1");
            break;
        }
        char name[24];
        po_tagname(p, name, sizeof name);
        const char *b = strchr(p, '[');
        const char *nx = strchr(p, '/');
        int same = b && (!nx || b < nx) ? atoi(b + 1) : 1;
        int c = po_child_elem(&t, cur, name, same, 0);
        if (c < 0) break;   /* hasta donde se pueda: el capítulo y el último elemento que exista */
        cur = c;
        l += snprintf(cfi + l, sizeof cfi - l, "/%d", 2 * t.n[cur].elem_pos);
        p = nx ? nx : p + strlen(p);
    }
    free(t.n);
    free(x);
    if (!ok) return -1;
    snprintf(out, n, "pbr:/webkit?##epubcfi(%s)", cfi);
    return 0;
}

/* ---------- CFI → XPointer ---------- */
static int po_cfi_to_xpath(const char *epub, const char *pos, char *out, size_t n)
{
    const char *c = strstr(pos, "epubcfi(");
    c = c ? c + 8 : pos;
    if (strncmp(c, "/6/", 3)) return -1;
    int k = atoi(c + 3) / 2;
    const char *p = strchr(c, '!');
    if (k < 1 || !p) return -1;
    p++;
    char *x = po_chapter(epub, k);
    if (!x) return -1;
    PoTree t;
    if (po_parse(x, &t)) { free(x); return -1; }
    char xp[512];
    int l = snprintf(xp, sizeof xp, "/body/DocFragment[%d]", k), cur = 0, ok = 1;
    while (*p == '/') {
        int s = atoi(p + 1);
        p++;
        while (isdigit((unsigned char)*p)) p++;
        long off = 0;
        if (*p == ':') { off = atol(p + 1); p++; while (isdigit((unsigned char)*p)) p++; }
        if (*p == '[') { const char *e = strchr(p, ']'); p = e ? e + 1 : p + strlen(p); }
        if (s % 2 == 0) {
            int ch = po_child_elem(&t, cur, NULL, 0, s / 2);
            if (ch < 0) { ok = cur > 0; break; }
            cur = ch;
            l += snprintf(xp + l, sizeof xp - l, "/%s[%d]", t.n[cur].name, t.n[cur].same_idx);
        } else {
            /* el texto tras (s-1)/2 elementos; si es solo espacio, el elemento basta */
            int tn = -1;
            for (int i = cur + 1; i < t.count; i++)
                if (t.n[i].parent == cur && t.n[i].text && t.n[i].elems_before == (s - 1) / 2) { tn = i; break; }
            if (tn >= 0 && (!t.n[tn].blank || off))
                l += snprintf(xp + l, sizeof xp - l, "/text()[%d].%ld", t.n[tn].text_idx, po_u16_to_cp(&t.n[tn], off));
            break;
        }
    }
    free(t.n);
    free(x);
    if (!ok || cur <= 0) return -1;
    /* DocFragment[k] va seguido del <body> del capítulo, que el bucle ya añadió como body[1] */
    char *b = strstr(xp, "]/body[1]");
    if (b) memmove(b + 6, b + 9, strlen(b + 9) + 1);
    snprintf(out, n, "%s", xp);
    return 0;
}


/* ---------- CFI → carácter del capítulo, como lo cuenta CrossPoint ----------
 * CrossPoint pinta un subrayado en el texto si sabe en qué carácter del capítulo empieza y
 * acaba: cuenta los códigos Unicode de todo el texto dentro de <body>, salvo el de head, style,
 * script, title y rp (ChapterHtmlSlimParser::characterData). Un salto de línea \r\n es uno solo,
 * como lo deja expat. */
static int po_invisible(const char *n)
{
    return !strcmp(n, "head") || !strcmp(n, "style") || !strcmp(n, "script") || !strcmp(n, "title") || !strcmp(n, "rp");
}

/* Códigos Unicode del trozo de texto, hasta `u16` unidades UTF-16 (-1 = todo) */
static long po_cps(const PoNode *n, long u16)
{
    long cp = 0, u = 0;
    const char *s = n->src, *end = n->src + n->srclen;
    while (s < end && (u16 < 0 || u < u16)) {
        if (*s == '\r' && s + 1 < end && s[1] == '\n') { s++; continue; }
        unsigned c;
        s += po_char(s, end, &c);
        u += c > 0xFFFF ? 2 : 1;
        cp++;
    }
    return cp;
}

/* ¿Cuenta este trozo de texto? Dentro de <body> y fuera de lo invisible. */
static int po_counts(const PoTree *t, int i)
{
    int body = 0;
    for (int a = t->n[i].parent; a >= 0; a = t->n[a].parent) {
        if (po_invisible(t->n[a].name)) return 0;
        if (!strcmp(t->n[a].name, "body")) body = 1;
    }
    return body;
}

/* Un punto del capítulo (lo de después de «!» en el CFI) → carácter según CrossPoint, o -1 */
static long po_cfi_point(const PoTree *t, const char *p)
{
    int cur = 0, tn = -1;
    long off = 0;
    while (*p == '/') {
        int s = atoi(p + 1);
        p++;
        while (isdigit((unsigned char)*p)) p++;
        off = 0;
        if (*p == ':') { off = atol(p + 1); p++; while (isdigit((unsigned char)*p)) p++; }
        if (*p == '[') { const char *e = strchr(p, ']'); p = e ? e + 1 : p + strlen(p); }
        if (s % 2 == 0) {
            int ch = po_child_elem(t, cur, NULL, 0, s / 2);
            if (ch < 0) return -1;
            cur = ch;
        } else {
            for (int i = cur + 1; i < t->count; i++)
                if (t->n[i].parent == cur && t->n[i].text && t->n[i].elems_before == (s - 1) / 2) { tn = i; break; }
            break;
        }
    }
    int upto = tn >= 0 ? tn : cur;   /* todo el texto anterior, en el orden del documento */
    long total = 0;
    for (int i = 0; i < upto; i++) if (t->n[i].text && po_counts(t, i)) total += po_cps(&t->n[i], -1);
    if (tn >= 0 && po_counts(t, tn)) total += po_cps(&t->n[tn], off);
    return total;
}

/* begin y end de un subrayado de PocketBook (…epubcfi(/6/N!…)) → capítulo (desde 0) y
 * [inicio, fin) en caracteres de CrossPoint. 0 si fue bien. */
static int po_cfi_range(const char *epub, const char *begin, const char *end, int *spine, long *start, long *stop)
{
    const char *b = strstr(begin, "epubcfi(/6/"), *e = strstr(end, "epubcfi(/6/");
    if (!b || !e) return -1;
    int k = atoi(b + 11) / 2;
    if (k < 1 || atoi(e + 11) / 2 != k) return -1;   /* de un capítulo a otro: sin posición */
    const char *pb = strchr(b, '!'), *pe = strchr(e, '!');
    if (!pb || !pe) return -1;
    char *x = po_chapter(epub, k);
    if (!x) return -1;
    PoTree t;
    int r = -1;
    if (!po_parse(x, &t)) {
        long s0 = po_cfi_point(&t, pb + 1), s1 = po_cfi_point(&t, pe + 1);
        if (s0 >= 0 && s1 > s0) { *spine = k - 1; *start = s0; *stop = s1; r = 0; }
        free(t.n);
    }
    free(x);
    return r;
}


/* ---------- carácter de CrossPoint → CFI (lo de arriba, al revés) ----------
 * Para traer al PocketBook los subrayados de otro lector: el trozo de texto que contiene ese
 * carácter, el camino de elementos desde <body> y la posición en UTF-16 dentro del trozo. */
static long po_u16_at(const PoNode *n, long cp)
{
    long c = 0, u = 0;
    const char *s = n->src, *end = n->src + n->srclen;
    while (s < end && c < cp) {
        if (*s == '\r' && s + 1 < end && s[1] == '\n') { s++; continue; }
        unsigned ch;
        s += po_char(s, end, &ch);
        u += ch > 0xFFFF ? 2 : 1;
        c++;
    }
    return u;
}

/* off → «/4/384/1:285» (sin «/6/N!»). `at_end`: si cae justo entre dos trozos, el de antes
 * (para el final de un subrayado). 0 si fue bien. */
static int po_offset_path(const PoTree *t, long off, int at_end, char *out, size_t n)
{
    long cum = 0;
    int tn = -1;
    long in = 0;
    for (int i = 0; i < t->count; i++) {
        if (!t->n[i].text || !po_counts(t, i)) continue;
        long len = po_cps(&t->n[i], -1);
        if (off < cum + len || (at_end && off == cum + len && len)) { tn = i; in = off - cum; break; }
        cum += len;
    }
    if (tn < 0) return -1;
    int chain[64], d = 0;
    for (int a = t->n[tn].parent; a > 0 && d < 64; a = t->n[a].parent) chain[d++] = a;   /* hasta <html>, sin él */
    size_t l = 0;
    out[0] = 0;
    for (int i = d - 1; i >= 0 && l < n; i--) l += snprintf(out + l, n - l, "/%d", 2 * t->n[chain[i]].elem_pos);
    if (l < n) snprintf(out + l, n - l, "/%d:%ld", 2 * t->n[tn].elems_before + 1, po_u16_at(&t->n[tn], in));
    return 0;
}

/* capítulo (desde 0) y [inicio, fin) de CrossPoint → begin y end como los guarda PocketBook
 * («#epubcfi(/6/N!…)»). 0 si fue bien. */
static int po_range_cfi(const char *epub, int spine, long start, long stop, char *begin, char *end, size_t n)
{
    if (spine < 0 || stop <= start) return -1;
    char *x = po_chapter(epub, spine + 1);
    if (!x) return -1;
    PoTree t;
    int r = -1;
    if (!po_parse(x, &t)) {
        char a[400], b[400];
        if (!po_offset_path(&t, start, 0, a, sizeof a) && !po_offset_path(&t, stop, 1, b, sizeof b)) {
            snprintf(begin, n, "#epubcfi(/6/%d!%s)", 2 * (spine + 1), a);
            snprintf(end, n, "#epubcfi(/6/%d!%s)", 2 * (spine + 1), b);
            r = 0;
        }
        free(t.n);
    }
    free(x);
    return r;
}

#endif
