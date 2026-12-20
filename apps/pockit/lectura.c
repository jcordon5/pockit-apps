/*
 * Lectura: tus estadísticas de lectura en el propio PocketBook, sin conectarlo a nada.
 *
 * Lee lo mismo que Cliply, directamente de las bases de datos del lector (solo lectura):
 *   system/explorer-3/explorer-3.db   biblioteca, página actual y total, última apertura, terminado
 *   system/config/books.db            subrayados y palabras guardadas desde el diccionario
 * Las portadas salen de la caché del propio lector (system/cover_chache/1/<ruta>.png).
 * SQLite se carga con dlopen: el lector trae libsqlite3.so.0 y el SDK no trae su cabecera.
 */
#include "inkview.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../common/md.h"
#include "../../common/ai.h"
#include "../../common/epub.h"
#include "pockit.h"
/* en Pockit, «cerrar» un módulo es volver al Inicio */
#define CloseApp pockit_home

#define EXPLORER FLASHDIR "/system/explorer-3/explorer-3.db"
#define BOOKSDB FLASHDIR "/system/config/books.db"
#define COVERS FLASHDIR "/system/cover_chache/1"

#define SOFT 0x777777
#define LINE 0xC8C8C8
#define M 64
#define TABS_H 110
#define MAX_BOOKS 2000
#define MAX_MARKS 5000

/* ---------- SQLite por dlopen ---------- */
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
static int (*db_open)(const char *, sqlite3 **, int, const char *);
static int (*db_prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
static int (*db_step)(sqlite3_stmt *);
static const unsigned char *(*db_text)(sqlite3_stmt *, int);
static long long (*db_int)(sqlite3_stmt *, int);
static int (*db_bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
static int (*db_finalize)(sqlite3_stmt *);
static int (*db_close)(sqlite3 *);
#define SQLITE_ROW 100
#define SQLITE_OPEN_READONLY 1

static int load_sqlite(void)
{
    void *h = dlopen("libsqlite3.so.0", RTLD_NOW);
    if (!h) h = dlopen("libsqlite3.so", RTLD_NOW);
    if (!h) return 0;
    db_open = dlsym(h, "sqlite3_open_v2");
    db_prepare = dlsym(h, "sqlite3_prepare_v2");
    db_step = dlsym(h, "sqlite3_step");
    db_text = dlsym(h, "sqlite3_column_text");
    db_int = dlsym(h, "sqlite3_column_int64");
    db_bind_text = dlsym(h, "sqlite3_bind_text");
    db_finalize = dlsym(h, "sqlite3_finalize");
    db_close = dlsym(h, "sqlite3_close");
    return db_open && db_prepare && db_step && db_text && db_int && db_finalize && db_close;
}

static const char *col(sqlite3_stmt *s, int i) { const unsigned char *t = db_text(s, i); return t ? (const char *)t : ""; }

/* ---------- datos ---------- */
typedef struct {
    char *title, *author, *cover, *path, *position;
    long added, opened, completed_ts;
    int page, pages, done, marks, words;
    int gone;          /* ya no está en el lector: sale de su ficha en Libros/<etiqueta>/ */
    char *shelf;       /* su archivo en Pockit/Biblioteca (y en /Pockit/Biblioteca de Dropbox), o NULL */
    double progress;   /* -1 si no se sabe */
} Book;
typedef struct { char *text, *note, *book, *extra; long ts; int word, remote; } Mark;   /* remote: de otro lector, por Dropbox */

static Book books[MAX_BOOKS];
static int nbooks;
static Mark marks[MAX_MARKS];
static int nmarks, nwords;
static char error_msg[200];

static const char *BOOK_EXT[] = { "epub", "pdf", "fb2", "mobi", "azw", "azw3", "djvu", "txt", "rtf", "doc", "docx", "cbz", "cbr", "chm", "html", "htm", "prc", "odt",
                                  "acsm", "lcpl", NULL };   /* préstamos de biblioteca: el lector baja el libro al abrirlos */

static int is_book(const char *fn)
{
    const char *dot = strrchr(fn, '.');
    if (!dot) return 0;
    char e[16];
    snprintf(e, sizeof e, "%s", dot + 1);
    for (char *p = e; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    for (int i = 0; BOOK_EXT[i]; i++) if (!strcmp(e, BOOK_EXT[i])) return 1;
    return 0;
}

/* Valor de "key":"..." en un JSON pequeño (sin escapes raros más allá de \" y \n). */
static char *json_text(const char *s, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = s ? strstr(s, pat) : NULL;
    if (!p && s) { snprintf(pat, sizeof pat, "\"%s\": \"", key); p = strstr(s, pat); }
    if (!p) return NULL;
    p += strlen(pat);
    char *out = malloc(strlen(p) + 1), *o = out;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) { p++; *o++ = *p == 'n' ? ' ' : *p; p++; }
        else *o++ = *p++;
    }
    *o = 0;
    return out;
}
static long json_long(const char *s, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = s ? strstr(s, pat) : NULL;
    return p ? atol(p + strlen(pat)) : 0;
}

static Book *book_by_title(const char *t)
{
    for (int i = 0; i < nbooks; i++) if (!strcmp(books[i].title, t)) return &books[i];
    return NULL;
}

static int by_opened(const void *a, const void *b)
{
    const Book *x = a, *y = b;
    if (x->opened != y->opened) return x->opened < y->opened ? 1 : -1;
    return x->added < y->added ? 1 : x->added > y->added ? -1 : 0;
}
static int by_ts(const void *a, const void *b) { long x = ((const Mark *)a)->ts, y = ((const Mark *)b)->ts; return x < y ? 1 : x > y ? -1 : 0; }

/* Ficha mínima de cada libro empezado, en Libros/<etiqueta>/ficha.ini: si lo borras del
 * lector, sigue saliendo en Lectura (con sus subrayados, resúmenes y notas). No es .txt:
 * el lector cree que un .txt es un libro y lo pone en la biblioteca (la 2.2.0 lo hacía). */
static void save_ficha(const Book *b)
{
    char dir[800], p[900], now[2600], old[2600] = "";
    pockit_book_dir(b->title, dir, sizeof dir);
    snprintf(p, sizeof p, "%s/ficha.txt", dir);
    remove(p);
    snprintf(p, sizeof p, "%s/ficha.ini", dir);
    snprintf(now, sizeof now, "title=%s\nauthor=%s\ncover=%s\nadded=%ld\nopened=%ld\ncompleted=%ld\npage=%d\npages=%d\ndone=%d\n%s%s%s",
             b->title, b->author, b->cover, b->added, b->opened, b->completed_ts, b->page, b->pages, b->done,
             b->shelf ? "file=" : "", b->shelf ? b->shelf : "", b->shelf ? "\n" : "");
    FILE *f = fopen(p, "r");
    if (f) { size_t r = fread(old, 1, sizeof old - 1, f); old[r] = 0; fclose(f); }
    if (strcmp(old, now) && (f = fopen(p, "w"))) { fputs(now, f); fclose(f); }   /* solo si cambió: con Dropbox, cada escritura se sube */
}

static void load_gone(void)
{
    char libros[700];
    pockit_path(libros, sizeof libros, "Libros");
    DIR *d = opendir(libros);
    struct dirent *e;
    while (d && (e = readdir(d)) && nbooks < MAX_BOOKS) {
        if (e->d_name[0] == '.') continue;
        char p[1100], old[1100], line[1300];
        snprintf(p, sizeof p, "%s/%s/ficha.ini", libros, e->d_name);
        snprintf(old, sizeof old, "%s/%s/ficha.txt", libros, e->d_name);
        rename(old, p);   /* las de la 2.2.0 */
        FILE *f = fopen(p, "r");
        if (!f) continue;
        Book b = { 0 };
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\n")] = 0;
            char *v = strchr(line, '=');
            if (!v) continue;
            *v++ = 0;
            if (!strcmp(line, "title")) b.title = strdup(v);
            else if (!strcmp(line, "author")) b.author = strdup(v);
            else if (!strcmp(line, "cover")) b.cover = strdup(v);
            else if (!strcmp(line, "added")) b.added = atol(v);
            else if (!strcmp(line, "opened")) b.opened = atol(v);
            else if (!strcmp(line, "completed")) b.completed_ts = atol(v);
            else if (!strcmp(line, "page")) b.page = atoi(v);
            else if (!strcmp(line, "pages")) b.pages = atoi(v);
            else if (!strcmp(line, "done")) b.done = atoi(v);
            else if (!strcmp(line, "file") && v[0]) b.shelf = strdup(v);
        }
        fclose(f);
        if (!b.title || book_by_title(b.title)) { free(b.title); free(b.author); free(b.cover); continue; }
        b.author = b.author ? b.author : strdup("");
        b.cover = b.cover ? b.cover : strdup("");
        b.path = strdup("");
        b.position = strdup("");
        b.progress = b.pages > 0 ? (double)b.page / b.pages : -1;
        b.gone = 1;
        books[nbooks++] = b;
    }
    if (d) closedir(d);
}

/* Algunos diccionarios guardan la definición con formato HTML («<div><b>1.</b> …</div>»):
 * se queda el texto, cada bloque en su línea. */
static void strip_html(char *s)
{
    char *w = s;
    for (char *r = s; *r; ) {
        if (*r == '<') {
            int block = !strncasecmp(r, "<div", 4) || !strncasecmp(r, "</div", 5) || !strncasecmp(r, "<br", 3) || !strncasecmp(r, "<p", 2) || !strncasecmp(r, "</p", 3);
            char *e = strchr(r, '>');
            if (!e) break;
            if (block && w > s && w[-1] != '\n') *w++ = '\n';
            r = e + 1;
            continue;
        }
        if (*r == '&') {
            static const char *ENT[][2] = { { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&#39;", "'" }, { "&nbsp;", " " } };
            int done = 0;
            for (int i = 0; i < 6 && !done; i++) { size_t l = strlen(ENT[i][0]); if (!strncmp(r, ENT[i][0], l)) { *w++ = ENT[i][1][0]; r += l; done = 1; } }
            if (done) continue;
        }
        *w++ = *r++;
    }
    *w = 0;
    while (w > s && (w[-1] == '\n' || w[-1] == ' ')) *--w = 0;
}

/* ---------- subrayados de todos tus lectores ----------
 * Cada lector escribe SOLO los suyos en Libros/<etiqueta>/subrayados/<lector>.tsv: un archivo con un
 * único dueño nunca choca al sincronizar, tengas dos lectores o diez. Libros/<etiqueta>/subrayados.md
 * (lo que lee la web) se hace juntando todos esos archivos, siempre igual a partir de los mismos datos,
 * así que todos los lectores llegan al mismo texto. Pockit también enseña los subrayados y palabras
 * de tus otros lectores (remote).
 * Líneas del .tsv: «#\t<título>», «m\t<cuándo>\t<texto>\t<nota>» (subrayado),
 * «w\t<cuándo>\t<palabra>\t<definición>\t<contexto>» y «v\t<estado>\t<palabra>» (aprendida o quitada aquí). */
static char vstate[MAX_MARKS];   /* por marca: 0 por aprender, 'a' aprendida, 'q' quitada, '-' por aprender a propósito */
static char rstate[MAX_MARKS];   /* lo mismo, según tus otros lectores */

static const char *lector_id(void)
{
    static char id[80];
    if (id[0]) return id;
    const char *path = FLASHDIR "/system/config/pockit/lector.txt";
    FILE *f = fopen(path, "r");
    if (f) { if (fgets(id, sizeof id, f)) id[strcspn(id, "\r\n")] = 0; fclose(f); }
    if (id[0]) return id;
    char raw[80] = "Lector";
    const char *serial = "";
#ifndef EMULATOR
    const char *model = GetDeviceModel();
    if (model && model[0]) snprintf(raw, sizeof raw, "%s", model);
    serial = GetSerialNumber();
    if (!serial) serial = "";
#endif
    char tail[8];
    size_t sl = strlen(serial);
    if (sl >= 4) snprintf(tail, sizeof tail, "%s", serial + sl - 4);
    else { srand((unsigned)time(NULL) ^ (unsigned)getpid()); snprintf(tail, sizeof tail, "%04x", rand() & 0xffff); }
    int o = 0;
    for (const char *p = raw; *p && o < 50; p++) id[o++] = (*p == '/' || *p == '\\' || *p == ':' || *p == '\t' || *p == '\n') ? '-' : *p;
    snprintf(id + o, sizeof id - o, " (%s)", tail);
    mkdir(FLASHDIR "/system/config/pockit", 0755);
    if ((f = fopen(path, "w"))) { fprintf(f, "%s\n", id); fclose(f); }
    return id;
}

static void tsv_put(JBuf *b, const char *s)
{
    for (; s && *s; s++) {
        if (*s == '\t') jb_cat(b, "\\t");
        else if (*s == '\n') jb_cat(b, "\\n");
        else if (*s == '\r') continue;
        else if (*s == '\\') jb_cat(b, "\\\\");
        else jb_put(b, s, 1);
    }
}
static void tsv_unescape(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '\\' && r[1]) { r++; *w++ = *r == 't' ? '\t' : *r == 'n' ? '\n' : *r; }
        else *w++ = *r;
    }
    *w = 0;
}
/* Parte una línea en campos (in situ). Devuelve cuántos. */
static int tsv_split(char *line, char **f, int max)
{
    int n = 0;
    line[strcspn(line, "\r\n")] = 0;
    for (char *p = line; n < max; ) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t) break;
        *t = 0;
        p = t + 1;
    }
    for (int i = 0; i < n; i++) tsv_unescape(f[i]);
    return n;
}

/* escribe solo si cambió (para no subir nada a Dropbox sin motivo) */
static void write_if_changed(const char *p, const JBuf *md)
{
    FILE *f = fopen(p, "r");
    int same = 0;
    if (f) {
        char *old = malloc(md->len + 2);
        size_t r = fread(old, 1, md->len + 1, f);
        same = r == (size_t)md->len && !memcmp(old, md->s, md->len);
        free(old);
        fclose(f);
    }
    if (!same && (f = fopen(p, "w"))) { fwrite(md->s, 1, md->len, f); fclose(f); }
}

static char *slurp(const char *p)
{
    FILE *f = fopen(p, "r");
    if (!f) return NULL;
    JBuf b = { 0 };
    char buf[4096];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) jb_put(&b, buf, r);
    fclose(f);
    if (!b.s) b.s = strdup("");
    return b.s;
}

/* Lo que hay en subrayados/ de un libro, de todos los lectores */
typedef struct { char kind; long ts; char *text, *note, *extra; char state; } Entry;
static int by_entry(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    if (x->ts != y->ts) return x->ts < y->ts ? -1 : 1;
    return strcmp(x->text, y->text);
}

/* Junta los subrayados de todos los lectores de un libro en subrayados.md. */
static void merge_book(const char *dir)
{
    static const char *MES_ES[] = { "ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic" };
    static const char *MES_EN[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const char **MES = pockit_en() ? MES_EN : MES_ES;
    char sub[900];
    snprintf(sub, sizeof sub, "%s/subrayados", dir);
    DIR *d = opendir(sub);
    if (!d) return;
    /* los archivos en orden de nombre: el mismo resultado en todos los lectores */
    char *names[64];
    int nn = 0;
    struct dirent *e;
    while ((e = readdir(d)) && nn < 64) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] != '.' && l > 4 && !strcmp(e->d_name + l - 4, ".tsv")) names[nn++] = strdup(e->d_name);
    }
    closedir(d);
    for (int i = 0; i < nn; i++) for (int j = i + 1; j < nn; j++) if (strcmp(names[j], names[i]) < 0) { char *t = names[i]; names[i] = names[j]; names[j] = t; }
    static Entry ent[MAX_MARKS];
    int ne = 0;
    char title[300] = "";
    char *bufs[64];
    int nb = 0, nst = 0;
    static char sts[MAX_MARKS];
    static char *stw[MAX_MARKS];
    for (int i = 0; i < nn; i++) {
        char p[1100];
        snprintf(p, sizeof p, "%s/%s", sub, names[i]);
        char *txt = slurp(p);
        free(names[i]);
        if (!txt) continue;
        bufs[nb++] = txt;
        for (char *line = txt, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            char *f[6];
            int n = tsv_split(line, f, 6);
            if (n >= 2 && !strcmp(f[0], "#")) { if (!title[0]) snprintf(title, sizeof title, "%s", f[1]); continue; }
            if (n >= 3 && !strcmp(f[0], "v")) { if (nst < MAX_MARKS) { sts[nst] = f[1][0]; stw[nst++] = f[2]; } continue; }
            if (n < 3 || (f[0][0] != 'm' && f[0][0] != 'w') || !f[2][0] || ne >= MAX_MARKS) continue;
            int dup = 0;
            for (int k = 0; k < ne && !dup; k++) dup = ent[k].kind == f[0][0] && !strcmp(ent[k].text, f[2]);
            if (dup) continue;   /* el mismo subrayado en dos lectores */
            ent[ne++] = (Entry){ f[0][0], atol(f[1]), f[2], n > 3 ? f[3] : "", n > 4 ? f[4] : "", 0 };
        }
    }
    /* estados de las palabras («v»): quitada gana a aprendida */
    for (int i = 0; i < nst; i++)
        for (int k = 0; k < ne; k++)
            if (ent[k].kind == 'w' && !strcmp(ent[k].text, stw[i]) && (sts[i] == 'q' || (sts[i] == 'a' && ent[k].state != 'q'))) ent[k].state = sts[i];
    char md_path[1000];
    snprintf(md_path, sizeof md_path, "%s/subrayados.md", dir);
    if (!ne) { remove(md_path); for (int i = 0; i < nb; i++) free(bufs[i]); return; }
    qsort(ent, ne, sizeof *ent, by_entry);   /* del más viejo al más nuevo: el orden de lectura */
    JBuf md = { 0 };
    char line[600];
    snprintf(line, sizeof line, T("# Subrayados de «%s»\n"), title);
    jb_cat(&md, line);
    for (int pass = 0; pass < 2; pass++) {
        int first = 1;
        for (int i = 0; i < ne; i++) {
            Entry *m = &ent[i];
            if ((m->kind == 'w') != pass || (pass && m->state == 'q')) continue;
            if (first && pass) jb_cat(&md, T("\n## Palabras\n"));
            first = 0;
            struct tm tm;
            time_t t = m->ts;
            localtime_r(&t, &tm);
            if (!pass) {
                jb_cat(&md, "\n> ");
                for (const char *q = m->text; *q; q++) { if (*q == '\n') jb_cat(&md, "\n> "); else jb_put(&md, q, 1); }
                if (m->note[0]) { jb_cat(&md, "\n\n"); jb_cat(&md, m->note); }
                snprintf(line, sizeof line, "\n\n*%d %s %d*\n", tm.tm_mday, MES[tm.tm_mon], tm.tm_year + 1900);
                jb_cat(&md, line);
            } else {
                snprintf(line, sizeof line, "\n- **%s**%s: ", m->text, m->state == 'a' ? T(" (aprendida)") : "");
                jb_cat(&md, line);
                char def[300];
                snprintf(def, sizeof def, "%.250s", m->note);
                for (char *q = def; *q; q++) if (*q == '\n') *q = ' ';
                jb_cat(&md, def);
            }
        }
    }
    jb_cat(&md, "\n");
    write_if_changed(md_path, &md);
    free(md.s);
    for (int i = 0; i < nb; i++) free(bufs[i]);
}

/* Tras sincronizar: rehace subrayados.md de los libros (pueden haber llegado los de otro lector). */
void pockit_marks_merge(void)
{
    char libros[700];
    pockit_path(libros, sizeof libros, "Libros");
    DIR *d = opendir(libros);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char dir[1000];
        snprintf(dir, sizeof dir, "%s/%s", libros, e->d_name);
        merge_book(dir);
    }
    closedir(d);
}

/* Libros/<etiqueta>/ de un libro, sin crearla */
static void book_dir_peek(const char *title, char *out, size_t n)
{
    char tag[64], libros[700];
    pockit_tag(title, tag, sizeof tag);
    pockit_path(libros, sizeof libros, "Libros");
    snprintf(out, n, "%s/%s", libros, tag);
}

/* Los subrayados y palabras de ESTE lector, a su archivo de cada libro; luego se junta todo. */
static void export_marks(void)
{
    const char *me = lector_id();
    for (int b = 0; b < nbooks; b++) {
        Book *bk = &books[b];
        char dir[800], sub[900], p[1100];
        book_dir_peek(bk->title, dir, sizeof dir);
        snprintf(sub, sizeof sub, "%s/subrayados", dir);
        snprintf(p, sizeof p, "%s/%s.tsv", sub, me);
        JBuf t = { 0 };
        int any = 0;
        jb_cat(&t, "#\t");
        tsv_put(&t, bk->title);
        jb_cat(&t, "\n");
        for (int i = nmarks - 1; i >= 0; i--) {
            Mark *m = &marks[i];
            if (strcmp(m->book, bk->title)) continue;
            char n[32];
            if (!m->remote) {
                snprintf(n, sizeof n, "%c\t%ld\t", m->word ? 'w' : 'm', m->ts);
                jb_cat(&t, n);
                tsv_put(&t, m->text);
                jb_cat(&t, "\t");
                tsv_put(&t, m->note ? m->note : "");
                if (m->word) { jb_cat(&t, "\t"); tsv_put(&t, m->extra ? m->extra : ""); }
                jb_cat(&t, "\n");
                any = 1;
            }
            if (m->word && (vstate[i] == 'a' || vstate[i] == 'q') && vstate[i] != rstate[i]) {   /* lo que se decidió aquí */
                snprintf(n, sizeof n, "v\t%c\t", vstate[i]);
                jb_cat(&t, n);
                tsv_put(&t, m->text);
                jb_cat(&t, "\n");
                any = 1;
            }
        }
        struct stat sb;
        if (any) { mkdir(dir, 0755); mkdir(sub, 0755); write_if_changed(p, &t); }
        else if (!stat(p, &sb)) remove(p);   /* los borraste todos en este lector */
        free(t.s);
        /* hasta la 2.6, subrayados.md lo escribía directamente cada lector: es su versión */
        if (!stat(sub, &sb)) merge_book(dir);
    }
}

/* Los de tus otros lectores, para verlos también aquí (solo de los libros que conoce este lector). */
static void load_remote_marks(void)
{
    const char *me = lector_id();
    for (int b = 0; b < nbooks; b++) {
        char dir[800], sub[900];
        book_dir_peek(books[b].title, dir, sizeof dir);
        snprintf(sub, sizeof sub, "%s/subrayados", dir);
        DIR *d = opendir(sub);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (e->d_name[0] == '.' || l < 5 || strcmp(e->d_name + l - 4, ".tsv")) continue;
            if (!strncmp(e->d_name, me, l - 4) && strlen(me) == l - 4) continue;   /* el mío */
            char p[1100];
            snprintf(p, sizeof p, "%s/%s", sub, e->d_name);
            char *txt = slurp(p);
            if (!txt) continue;
            for (char *line = txt, *next; line && *line; line = next) {
                next = strchr(line, '\n');
                if (next) *next++ = 0;
                char *f[6];
                int n = tsv_split(line, f, 6);
                if (n < 3 || (f[0][0] != 'm' && f[0][0] != 'w') || !f[2][0] || nmarks >= MAX_MARKS) continue;
                int word = f[0][0] == 'w', dup = 0;
                for (int k = 0; k < nmarks && !dup; k++) dup = marks[k].word == word && !strcmp(marks[k].book, books[b].title) && !strcmp(marks[k].text, f[2]);
                if (dup) continue;
                Mark *m = &marks[nmarks++];
                *m = (Mark){ strdup(f[2]), strdup(n > 3 ? f[3] : ""), strdup(books[b].title), word && n > 4 ? strdup(f[4]) : NULL, atol(f[1]), word, 1 };
                if (word) { nwords++; books[b].words++; } else books[b].marks++;
            }
            free(txt);
        }
        closedir(d);
    }
}

/* Estados de palabras que vienen de tus otros lectores («v»): se aplican tras ordenar las marcas. */
static void load_remote_states(void)
{
    const char *me = lector_id();
    for (int b = 0; b < nbooks; b++) {
        char dir[800], sub[900];
        book_dir_peek(books[b].title, dir, sizeof dir);
        snprintf(sub, sizeof sub, "%s/subrayados", dir);
        DIR *d = opendir(sub);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (e->d_name[0] == '.' || l < 5 || strcmp(e->d_name + l - 4, ".tsv")) continue;
            if (!strncmp(e->d_name, me, l - 4) && strlen(me) == l - 4) continue;
            char p[1100];
            snprintf(p, sizeof p, "%s/%s", sub, e->d_name);
            char *txt = slurp(p);
            if (!txt) continue;
            for (char *line = txt, *next; line && *line; line = next) {
                next = strchr(line, '\n');
                if (next) *next++ = 0;
                char *f[4];
                if (tsv_split(line, f, 4) < 3 || strcmp(f[0], "v")) continue;
                for (int i = 0; i < nmarks; i++)
                    if (marks[i].word && !strcmp(marks[i].book, books[b].title) && !strcmp(marks[i].text, f[2]) && (f[1][0] == 'q' || (f[1][0] == 'a' && rstate[i] != 'q')))
                        rstate[i] = f[1][0];
            }
            free(txt);
        }
        closedir(d);
    }
}

static int data_loaded;
static void load_data(void)
{
    if (data_loaded) return;
    data_loaded = 1;
    if (!load_sqlite()) { snprintf(error_msg, sizeof error_msg, T("No se encuentra SQLite en el lector.")); return; }
    sqlite3 *lib = NULL, *meta = NULL;
    if (db_open(EXPLORER, &lib, SQLITE_OPEN_READONLY, NULL)) { snprintf(error_msg, sizeof error_msg, T("No se puede abrir la biblioteca.")); return; }
    sqlite3_stmt *st;
    const char *q =
        "select b.title, b.author, f.filename, fo.name, b.ts_added, s.cpage, s.npage, s.opentime, s.completed, s.completed_ts, s.position "
        "from books_impl b join files f on f.book_id = b.id join folders fo on fo.id = f.folder_id "
        "left join books_settings s on s.bookid = b.id where b.hidden = 0";
    if (!db_prepare(lib, q, -1, &st, NULL)) {
        while (db_step(st) == SQLITE_ROW && nbooks < MAX_BOOKS) {
            const char *fn = col(st, 2), *folder = col(st, 3), *author = col(st, 1);
            if (!is_book(fn) || !strcmp(author, "PocketBook International SA")) continue;
            if (strstr(folder, "/Pockit/") && !strstr(folder, "/Pockit/Biblioteca")) continue;   /* los archivos de Pockit no son libros; los de su Biblioteca, sí */
            char path[1024];
            snprintf(path, sizeof path, "%s/%s", folder, fn);
#ifndef EMULATOR
            struct stat sb;
            if (stat(path, &sb)) continue;   /* fichas de libros que ya no están */
#endif
            const char *title = col(st, 0);
            if (book_by_title(title[0] ? title : fn)) continue;   /* el mismo libro en dos carpetas */
            Book *b = &books[nbooks++];
            b->title = strdup(title[0] ? title : fn);
            b->author = strdup(author);
            b->added = db_int(st, 4);
            b->page = db_int(st, 5);
            b->pages = db_int(st, 6);
            b->opened = db_int(st, 7);
            b->completed_ts = db_int(st, 9);
            b->progress = b->pages > 0 ? (double)b->page / b->pages : -1;
            if (b->progress > 1) b->progress = 1;
            b->done = db_int(st, 8) || b->progress >= 0.99;
            const char *rel = strncmp(path, "/mnt/ext1/", 10) ? path : path + 10;
            char cover[1200];
            snprintf(cover, sizeof cover, COVERS "/%s.png", rel);
            b->cover = strdup(cover);
#ifdef EMULATOR
            if (!strncmp(path, "/mnt/ext1/", 10)) { char q[1100]; snprintf(q, sizeof q, FLASHDIR "/%s", path + 10); b->path = strdup(q); } else
#endif
            b->path = strdup(path);
            const char *sh = strstr(path, "/Pockit/Biblioteca/");
            b->shelf = sh ? strdup(sh + 19) : NULL;
            b->position = strdup(col(st, 10));
        }
        db_finalize(st);
    }
    db_close(lib);
    for (int i = 0; i < nbooks; i++) if (books[i].done || books[i].progress > 0 || books[i].shelf) save_ficha(&books[i]);
    load_gone();
    qsort(books, nbooks, sizeof *books, by_opened);

    if (db_open(BOOKSDB, &meta, SQLITE_OPEN_READONLY, NULL)) return;
    q = "select b.Title, "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.type'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.quotation'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.note'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.book_mark') "
        "from Items i join Books b on b.OID = i.ParentID where i.TypeID = 4";
    if (!db_prepare(meta, q, -1, &st, NULL)) {
        while (db_step(st) == SQLITE_ROW && nmarks < MAX_MARKS) {
            const char *type = col(st, 1), *quote = col(st, 2), *note = col(st, 3), *anchor = col(st, 4);
            if (strcmp(type, "highlight") && strcmp(type, "note")) continue;
            char *text = json_text(quote, "text");
            if (!text || !text[0]) { free(text); continue; }
            Mark *m = &marks[nmarks++];
            m->text = text;
            m->book = strdup(col(st, 0));
            m->ts = json_long(anchor, "created");
            /* «Guardar en notas» desde el diccionario: la nota es {"context":…,"text": definición} */
            m->word = ep_dict_word(text, anchor, note);
            if (m->word) {
                m->note = json_text(note, "text");
                if (m->note && strchr(m->note, '<')) strip_html(m->note);
                if (m->note) {
                    char *r = m->note, *w = m->note;
                    while (*r == ' ') r++;
                    size_t tl = strlen(m->text);
                    if (!strncmp(r, m->text, tl) && r[tl] == ' ') r += tl;
                    for (; *r; r++) {
                        if ((unsigned char)r[0] == 0xE2 && (unsigned char)r[1] == 0x80 && (unsigned char)r[2] == 0x83) { r += 2; continue; }   /* espacio largo del diccionario */
                        if (!(*r == ' ' && (w == m->note || w[-1] == ' '))) *w++ = *r;
                    }
                    *w = 0;
                    if (strlen(m->note) > 420) strcpy(m->note + 417, "…");
                }
                m->extra = json_text(note, "context");
                nwords++;
            } else {
                m->note = note[0] == '{' ? json_text(note, "text") : strdup(note);
            }
            Book *b = book_by_title(m->book);
            if (b) { if (m->word) b->words++; else b->marks++; }
        }
        db_finalize(st);
    }
    db_close(meta);
    load_remote_marks();
    qsort(marks, nmarks, sizeof *marks, by_ts);
}

/* ---------- vocabulario: aprendidas y quitadas (archivo propio, no se toca la base del lector) ---------- */
#define VOCAB FLASHDIR "/system/config/lectura-vocabulario.txt"

static void load_vocab(void)
{
    load_remote_states();
    for (int i = 0; i < nmarks; i++) vstate[i] = rstate[i];   /* lo de este lector, abajo, manda */
    FILE *f = fopen(VOCAB, "r");
    char buf[600];
    while (f && fgets(buf, sizeof buf, f)) {
        size_t l = strlen(buf);
        while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = 0;
        if (l < 3 || buf[1] != '\t') continue;
        for (int i = 0; i < nmarks; i++) if (marks[i].word && !strcmp(marks[i].text, buf + 2)) vstate[i] = buf[0];
    }
    if (f) fclose(f);    export_marks();   /* con el estado de las palabras ya leído */
}

static void save_vocab(void)
{
    FILE *f = fopen(VOCAB, "w");
    if (!f) return;
    for (int i = 0; i < nmarks; i++)   /* lo que viene de otro lector ya está en su archivo */
        if (marks[i].word && vstate[i] && vstate[i] != rstate[i]) fprintf(f, "%c\t%s\n", vstate[i], marks[i].text);
    fclose(f);
    export_marks();   /* para que tus otros lectores lo sepan */
}

/* ---------- actividad: cada cosa que el lector deja con fecha ---------- */
typedef struct { long ts; int kind; const char *book; } Event;   /* kind: 0 abierto, 1 terminado, 2 subrayado, 3 palabra */
static Event events[MAX_BOOKS * 2 + MAX_MARKS];
static int nevents;

static void build_events(void)
{
    nevents = 0;
    for (int i = 0; i < nbooks; i++) {
        if (books[i].opened) events[nevents++] = (Event){ books[i].opened, 0, books[i].title };
        if (books[i].done && books[i].completed_ts) events[nevents++] = (Event){ books[i].completed_ts, 1, books[i].title };
    }
    for (int i = 0; i < nmarks; i++) if (marks[i].ts) events[nevents++] = (Event){ marks[i].ts, marks[i].word ? 3 : 2, marks[i].book };
}

static long day_start(long t) { struct tm tm; time_t x = t; localtime_r(&x, &tm); tm.tm_hour = tm.tm_min = tm.tm_sec = 0; tm.tm_isdst = -1; return mktime(&tm); }

/* ---------- aspecto ---------- */
static ifont *f_title, *f_big, *f_huge, *f_head, *f_htitle, *f_body, *f_bold, *f_ital, *f_small, *f_smallb, *f_tab, *f_tabb, *f_tiny;
static int W, H, shown_once;
static enum { RESUMEN, ACTIVIDAD, LIBROS, SUBRAYADOS, PALABRAS, NTABS } tab = RESUMEN;
static int page_of[NTABS];
static int last_page_end;      /* ¿la página actual llega al final? */
static int detail_page;
static int cal_year, cal_month, cal_day;   /* mes que se ve en Actividad y día elegido (0 ninguno) */
static int card, card_back, vfilter;       /* tarjeta actual, si está dada la vuelta, filtro (0 por aprender, 1 aprendidas) */
static int vcards;                         /* 0 lista de palabras, 1 tarjetas */

static void refresh(void) { POCKIT_REFRESH(shown_once); }

static const char *MESES_ES[] = { "enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre", "octubre", "noviembre", "diciembre" };
static const char *MESES_EN[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
#define MESES (pockit_en() ? MESES_EN : MESES_ES)

static void ago(long t, char *out, size_t n)
{
    if (!t) { snprintf(out, n, T("sin abrir")); return; }
    long d = (day_start(time(NULL)) - day_start(t)) / 86400;
    if (d <= 0) snprintf(out, n, T("hoy"));
    else if (d == 1) snprintf(out, n, T("ayer"));
    else if (d < 30) snprintf(out, n, T("hace %ld días"), d);
    else if (d < 60) snprintf(out, n, T("hace un mes"));
    else if (d < 365) snprintf(out, n, T("hace %ld meses"), d / 30);
    else snprintf(out, n, T("hace más de un año"));
}

static void fecha(long t, char *out, size_t n)
{
    struct tm tm;
    time_t x = t;
    localtime_r(&x, &tm);
    snprintf(out, n, T("%d de %s de %d"), tm.tm_mday, MESES[tm.tm_mon], tm.tm_year + 1900);
}

static void bar(int x, int y, int w, int h, double p)
{
    DrawRect(x, y, w, h, BLACK);
    if (p > 0) FillArea(x, y, (int)(w * p), h, BLACK);
}

/* Portada escalada dentro de w×h; si no hay, un rectángulo con la inicial. */
/* PNG o JPEG (las portadas de los catálogos suelen venir en JPEG), según sus primeros bytes */
static ibitmap *load_img(const char *path, int w, int h)
{
    unsigned char m[4] = { 0 };
    FILE *f = path && path[0] ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    if (fread(m, 1, 4, f) != 4) m[0] = 0;
    fclose(f);
    if (m[0] == 0xFF && m[1] == 0xD8) return LoadJPEG(path, w, h, 100, 100, 1);
    return LoadPNG(path, 0);
}

static void cover(const Book *b, int x, int y, int w, int h)
{
    ibitmap *bm = load_img(b->cover, w, h);
    if (bm) {
        double s = (double)w / bm->width < (double)h / bm->height ? (double)w / bm->width : (double)h / bm->height;
        int cw = bm->width * s, ch = bm->height * s;
        StretchBitmap(x + (w - cw) / 2, y + (h - ch), cw, ch, bm, 0);
        DrawRect(x + (w - cw) / 2, y + (h - ch), cw, ch, LINE);
        free(bm);
    } else {
        FillArea(x, y, w, h, 0xE6E6E6);
        char ini[8] = { 0 };
        int l = (unsigned char)b->title[0] >= 0xC0 ? 2 : 1;
        memcpy(ini, b->title, l);
        SetFont(f_big, SOFT);
        DrawTextRect(x, y, w, h, ini, ALIGN_CENTER | VALIGN_MIDDLE);
    }
}

/* En pantallas estrechas (PocketBook Q, 788 px) algunas etiquetas no caben: se usa una letra menor */
static void fit_font(ifont *f, ifont *smaller, int color, const char *s, int w)
{
    SetFont(f, color);
    if (StringWidth(s) > w) SetFont(smaller, color);
}

static void draw_tabs(void)
{
    static const char *names[] = { "Resumen", "Actividad", "Libros", "Subrayados", "Palabras" };
    int y = H - TABS_H, tw = W / NTABS;
    FillArea(0, y, W, TABS_H, WHITE);
    DrawLine(0, y, W, y, BLACK);
    for (int i = 0; i < NTABS; i++) {
        int on = i == (int)tab;
        fit_font(on ? f_tabb : f_tab, on ? f_smallb : f_tiny, on ? BLACK : SOFT, T(names[i]), tw - 12);
        DrawTextRect(i * tw, y, tw, TABS_H, T(names[i]), ALIGN_CENTER | VALIGN_MIDDLE);
        if (on) FillArea(i * tw + 30, y + TABS_H - 14, tw - 60, 6, BLACK);
    }
}

/* «‹ Pockit», el título y una línea debajo; el contenido empieza en TOP */
#define TOP 240
static void header(const char *title, const char *sub)
{
    pockit_back();
    SetFont(f_title, BLACK);
    DrawString(M, 110, title);
    if (sub) { SetFont(f_small, SOFT); DrawTextRect(M, 186, W - 2 * M, 40, sub, ALIGN_LEFT | DOTS); }
}

/* Botones de página encima de las pestañas: «‹ Anterior    2 de 5    Siguiente ›». */
#define PAGER_H 90
static int detail = -1;        /* libro abierto en ficha, o -1 */
static int pager_y(void) { return (detail >= 0 ? H : H - TABS_H) - PAGER_H; }   /* la ficha no lleva pestañas abajo */
static void pager(int page, int pages)
{
    if (pages <= 1) return;
    int y = pager_y();
    DrawLine(M, y, W - M, y, LINE);
    char mid[40];
    snprintf(mid, sizeof mid, T("%d de %d"), page + 1, pages);
    SetFont(f_small, SOFT);
    DrawTextRect(0, y, W, PAGER_H, mid, ALIGN_CENTER | VALIGN_MIDDLE);
    SetFont(f_head, page > 0 ? BLACK : LINE);
    DrawTextRect(M, y, W / 3, PAGER_H, T("‹ Anterior"), ALIGN_LEFT | VALIGN_MIDDLE);
    SetFont(f_head, page + 1 < pages ? BLACK : LINE);
    DrawTextRect(W - M - W / 3, y, W / 3, PAGER_H, T("Siguiente ›"), ALIGN_RIGHT | VALIGN_MIDDLE);
}

/* ---------- Resumen ---------- */
static void stat_box(int x, int w, int y, int value, const char *label)
{
    char v[32];
    snprintf(v, sizeof v, "%d", value);
    SetFont(f_big, BLACK);
    DrawTextRect(x, y, w, 80, v, ALIGN_CENTER | VALIGN_MIDDLE);
    fit_font(f_small, f_tiny, SOFT, label, w - 6);
    DrawTextRect(x, y + 82, w, 40, label, ALIGN_CENTER);
}

static int active_day(long d0)
{
    for (int i = 0; i < nevents; i++) if (events[i].ts >= d0 && events[i].ts < d0 + 86400) return 1;
    return lectores_day(d0);   /* o en otro de tus lectores, según el servidor de sincronización */
}

static void reading_item(const Book *b, int y)
{
    cover(b, M, y, 120, 180);
    int tx = M + 150, tw = W - M - tx;
    SetFont(f_bold, BLACK);
    DrawTextRect(tx, y, tw, 50, b->title, ALIGN_LEFT | DOTS);
    SetFont(f_body, SOFT);
    DrawTextRect(tx, y + 50, tw, 44, b->author[0] ? b->author : " ", ALIGN_LEFT | DOTS);
    bar(tx, y + 112, tw, 14, b->progress);
    char info[120], when[40];
    ago(b->opened, when, sizeof when);
    snprintf(info, sizeof info, T("%d %%  ·  página %d de %d  ·  %s"), (int)(b->progress * 100 + 0.5), b->page, b->pages, when);
    SetFont(f_small, SOFT);
    DrawTextRect(tx, y + 140, tw, 40, info, ALIGN_LEFT | DOTS);
}

static int reading_idx[3], nreading, reading_y0;

static void draw_resumen(void)
{
    int done = 0, reading = 0, pages = 0, year_done = 0;
    long last = 0;
    time_t now = time(NULL);
    struct tm tn;
    localtime_r(&now, &tn);
    for (int i = 0; i < nbooks; i++) {
        Book *b = &books[i];
        if (b->done) done++; else if (b->progress > 0) reading++;
        pages += b->done ? b->pages : b->page;
        if (b->opened > last) last = b->opened;
        if (b->done && b->completed_ts) { struct tm tc; time_t c = b->completed_ts; localtime_r(&c, &tc); if (tc.tm_year == tn.tm_year) year_done++; }
    }
    char sub[120], a[40];
    ago(last, a, sizeof a);
    snprintf(sub, sizeof sub, T("Última lectura: %s"), a);
    header(T("Tu lectura"), sub);

    int y = TOP + 10, bw = (W - 2 * M) / 4;
    stat_box(M, bw, y, nbooks, T("libros"));
    stat_box(M + bw, bw, y, reading, T("a medias"));
    stat_box(M + 2 * bw, bw, y, done, T("terminados"));
    stat_box(M + 3 * bw, bw, y, pages, T("páginas leídas"));
    DrawLine(M, y + 150, W - M, y + 150, LINE);

    y += 180;
    SetFont(f_bold, BLACK);
    DrawString(M, y, T("Leyendo ahora"));
    y += 64;
    nreading = 0;
    reading_y0 = y;
    for (int i = 0; i < nbooks && nreading < 3 && y + 210 + 330 < H - TABS_H; i++) {   /* los que quepan sobre «Esta semana» */
        Book *b = &books[i];
        if (b->done || b->gone || b->progress <= 0 || (now - b->opened > 60 * 86400 && nreading)) continue;
        reading_item(b, y);
        reading_idx[nreading++] = i;
        y += 210;
    }
    if (!nreading) { SetFont(f_body, SOFT); DrawString(M, y, T("Ningún libro a medias.")); y += 70; }
    DrawLine(M, y, W - M, y, LINE);

    /* Esta semana, de lunes a domingo */
    y += 30;
    SetFont(f_bold, BLACK);
    DrawString(M, y, T("Esta semana"));
    y += 70;
    static const char *dn_es[] = { "L", "M", "X", "J", "V", "S", "D" }, *dn_en[] = { "M", "T", "W", "T", "F", "S", "S" };
    const char **dn = pockit_en() ? dn_en : dn_es;
    long today = day_start(now);
    int wd = (tn.tm_wday + 6) % 7, cw = (W - 2 * M) / 7, n_active = 0;
    for (int d = 0; d < 7; d++) {
        long d0 = today + (d - wd) * 86400L;
        int cx = M + d * cw + cw / 2, on = d <= wd && active_day(d0);
        n_active += on;
        SetFont(d == wd ? f_smallb : f_small, d == wd ? BLACK : SOFT);
        DrawTextRect(M + d * cw, y, cw, 36, dn[d], ALIGN_CENTER);
        if (on) FillArea(cx - 26, y + 46, 52, 52, BLACK);
        else DrawRect(cx - 26, y + 46, 52, 52, d > wd ? 0xE6E6E6 : LINE);
    }
    y += 120;
    char line[200];
    snprintf(line, sizeof line, T("%d terminado%s este año  ·  %d subrayado%s  ·  %d palabra%s"),
             year_done, year_done == 1 ? "" : "s", nmarks - nwords, nmarks - nwords == 1 ? "" : "s", nwords, nwords == 1 ? "" : "s");
    SetFont(f_small, SOFT);
    DrawTextRect(M, y, W - 2 * M, 44, line, ALIGN_CENTER);
}

/* ---------- Actividad: calendario por meses ---------- */
static int cal_top(void) { return TOP + 100; }
static int cal_cell_h(void) { return 96; }

static void draw_actividad(void)
{
    char t[60];
    snprintf(t, sizeof t, "%s %d", MESES[cal_month], cal_year);
    t[0] -= t[0] >= 'a' && t[0] <= 'z' ? 32 : 0;
    header(T("Actividad"), T("Días con lectura registrada en el lector"));
    SetFont(f_head, BLACK);
    DrawTextRect(M, TOP - 10, W - 2 * M, 70, t, ALIGN_CENTER | VALIGN_MIDDLE);
    DrawTextRect(M, TOP - 10, 120, 70, "‹", ALIGN_LEFT | VALIGN_MIDDLE);
    DrawTextRect(W - M - 120, TOP - 10, 120, 70, "›", ALIGN_RIGHT | VALIGN_MIDDLE);

    static const char *dn_es[] = { "L", "M", "X", "J", "V", "S", "D" }, *dn_en[] = { "M", "T", "W", "T", "F", "S", "S" };
    const char **dn = pockit_en() ? dn_en : dn_es;
    int cw = (W - 2 * M) / 7, ch = cal_cell_h(), y0 = cal_top();
    SetFont(f_small, SOFT);
    for (int d = 0; d < 7; d++) DrawTextRect(M + d * cw, y0 - 44, cw, 40, dn[d], ALIGN_CENTER);
    struct tm first = { 0 };
    first.tm_year = cal_year - 1900; first.tm_mon = cal_month; first.tm_mday = 1; first.tm_hour = 12; first.tm_isdst = -1;
    time_t f = mktime(&first);
    localtime_r(&f, &first);
    int off = (first.tm_wday + 6) % 7, days = 31, read_days = 0;
    for (int d = 28; d <= 31; d++) { struct tm x = first; x.tm_mday = d; time_t tt = mktime(&x); struct tm y; localtime_r(&tt, &y); if (y.tm_mon == cal_month) days = d; }
    long today = day_start(time(NULL));
    for (int d = 1; d <= days; d++) {
        int k = off + d - 1, r = k / 7, c = k % 7;
        int x = M + c * cw, y = y0 + r * ch;
        struct tm x2 = first; x2.tm_mday = d; x2.tm_hour = 0; time_t d0 = mktime(&x2);
        int on = active_day(d0), sel = d == cal_day;
        if (on) read_days++;
        char num[4];
        snprintf(num, sizeof num, "%d", d);
        if (on) { FillArea(x + 8, y + 6, cw - 16, ch - 12, BLACK); SetFont(f_bold, WHITE); }
        else { SetFont(f_body, d0 > today ? LINE : BLACK); }
        DrawTextRect(x, y, cw, ch, num, ALIGN_CENTER | VALIGN_MIDDLE);
        if (sel) for (int i = 0; i < 3; i++) DrawRect(x + 2 + i, y + i, cw - 4 - 2 * i, ch - 2 * i, on ? SOFT : BLACK);
        if (d0 == today && !on) DrawLine(x + cw / 2 - 16, y + ch - 18, x + cw / 2 + 16, y + ch - 18, BLACK);
    }
    int y = y0 + 6 * ch + 10;
    DrawLine(M, y, W - M, y, LINE);
    y += 24;
    char line[200];
    if (!cal_day) {
        snprintf(line, sizeof line, T("%d día%s con lectura en %s. Toca un día para ver qué pasó."), read_days, read_days == 1 ? "" : "s", MESES[cal_month]);
        SetFont(f_body, SOFT);
        DrawTextRect(M, y, W - 2 * M, 120, line, ALIGN_LEFT);
        return;
    }
    struct tm x2 = first; x2.tm_mday = cal_day; x2.tm_hour = 0; time_t d0 = mktime(&x2);
    snprintf(line, sizeof line, T("%d de %s"), cal_day, MESES[cal_month]);
    SetFont(f_bold, BLACK);
    DrawString(M, y, line);
    y += 60;
    int shown = 0;
    static const char *what[] = { "Abriste", "Terminaste", "Subrayaste en", "Guardaste una palabra de" };
    for (int k = 0; k < 4; k++)
        for (int i = 0; i < nevents && y < H - TABS_H - 50; i++) {
            if (events[i].kind != k || events[i].ts < d0 || events[i].ts >= d0 + 86400) continue;
            int dup = 0;
            for (int j = 0; j < i; j++) if (events[j].kind == k && events[j].ts >= d0 && events[j].ts < d0 + 86400 && !strcmp(events[j].book, events[i].book)) dup = 1;
            if (dup) continue;
            int count = 0;
            for (int j = 0; j < nevents; j++) if (events[j].kind == k && events[j].ts >= d0 && events[j].ts < d0 + 86400 && !strcmp(events[j].book, events[i].book)) count++;
            if (k >= 2 && count > 1) snprintf(line, sizeof line, T("%s «%s» (%d veces)"), T(what[k]), events[i].book, count);
            else snprintf(line, sizeof line, T("%s «%s»"), T(what[k]), events[i].book);
            SetFont(f_body, BLACK);
            DrawTextRect(M, y, W - 2 * M, 44, line, ALIGN_LEFT | DOTS);
            y += 52;
            shown++;
        }
    if (!shown) { SetFont(f_body, SOFT); DrawString(M, y, T("Sin actividad registrada.")); }
}

/* ---------- Libros ----------
 * Los de la biblioteca del lector y, delante, los de tu biblioteca en Dropbox (/Pockit/Biblioteca)
 * que aún no están en ella: sin descargar, o descargados pero aún sin pasar a la biblioteca.
 * Tocar uno de Dropbox: descargarlo, abrirlo, quitarlo del lector o borrarlo de Dropbox. */
#define BOOK_ROW 210
#define MAX_SHELF 500
static NubeBook shelf[MAX_SHELF];
static int nshelf, shelf_loaded;
static int cloud_rows[MAX_SHELF], ncloud;   /* los de Dropbox que no son ya un libro de la lista */

static int in_shelf(const char *name)
{
    for (int i = 0; name && i < nshelf; i++) if (!strcmp(shelf[i].name, name)) return 1;
    return 0;
}
static void shelf_local(const char *name, char *out, size_t n) { snprintf(out, n, FLASHDIR "/Pockit/Biblioteca/%s", name); }
static int shelf_here(const char *name) { char p[1100]; struct stat sb; shelf_local(name, p, sizeof p); return !stat(p, &sb); }

/* Qué libros de tu biblioteca de Dropbox tiene este lector: Pockit/Lectores/<lector>.tsv, para que
 * la web enseñe en qué lector está descargado cada uno. Una línea por libro (relativo a Biblioteca). */
static void report_dir(const char *dir, const char *rel, JBuf *b, int depth)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t nl = strlen(e->d_name);
        if (e->d_name[0] == '.' || (nl > 4 && !strcmp(e->d_name + nl - 4, ".tmp"))) continue;   /* a medio bajar */
        char p[1100], r[1100];
        struct stat sb;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (stat(p, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { if (depth < 4) report_dir(p, r, b, depth + 1); }
        else { jb_cat(b, r); jb_cat(b, "\n"); }
    }
    closedir(d);
}
void pockit_shelf_report(void)
{
    if (!nube_linked()) return;
    JBuf b = { 0 };
    jb_cat(&b, "# ");
    jb_cat(&b, lector_id());
    jb_cat(&b, "\n");
    report_dir(FLASHDIR "/Pockit/Biblioteca", "", &b, 0);
    char dir[700], p[900];
    pockit_path(dir, sizeof dir, "Lectores");
    snprintf(p, sizeof p, "%s/%s.txt", dir, lector_id());
    remove(p);   /* hasta la 2.12.0 era .txt, y la biblioteca del lector lo tomaba por un libro */
    snprintf(p, sizeof p, "%s/%s.tsv", dir, lector_id());
    write_if_changed(p, &b);
    free(b.s);
}

static void load_shelf(void)
{
    nshelf = nube_linked() ? nube_books(shelf, MAX_SHELF) : 0;
    ncloud = 0;
    for (int i = 0; i < nshelf; i++) {
        int known = 0;
        for (int j = 0; j < nbooks && !known; j++) known = books[j].shelf && !strcmp(books[j].shelf, shelf[i].name);
        if (!known) cloud_rows[ncloud++] = i;
    }
    shelf_loaded = 1;
}

/* «Los_miserables_Victor_Hugo.epub» → «Los miserables Victor Hugo» */
static void pretty_name(const char *name, char *out, size_t n)
{
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
    snprintf(out, n, "%s", base);
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
    for (char *p = out; *p; p++) if (*p == '_') *p = ' ';
}

static void mb(long size, char *out, size_t n)
{
    if (size >= 1024 * 1024) snprintf(out, n, "%.1f MB", size / 1048576.0);
    else snprintf(out, n, "%ld KB", size / 1024 + 1);
    if (!pockit_en()) for (char *p = out; *p; p++) if (*p == '.') *p = ',';
}

/* Filtros y búsqueda, encima de la lista: «Todos · Leyendo · Terminados · En Dropbox    Buscar» */
enum { LF_ALL, LF_READING, LF_DONE, LF_CLOUD, LF_COUNT };
static const char *LF_NAMES[] = { "Todos", "Leyendo", "Terminados", "En Dropbox" };
static int lfilter;
static char lquery[120], lquery_kbd[120];
#define LIB_BAR 80
#define LIB_TOP (TOP + LIB_BAR)
static int lchip_x[LF_COUNT + 1], lchip_w[LF_COUNT + 1];   /* el último: buscar */
static int lrows[MAX_SHELF + MAX_BOOKS], nlrows;           /* >= 0 libro; < 0 de Dropbox: -(k + 1) en cloud_rows */

static int libros_rows(void) { return (H - TABS_H - PAGER_H - LIB_TOP) / BOOK_ROW; }

static int matches(const char *a, const char *b)
{
    if (!lquery[0]) return 1;
    char q[200], t[700];
    pockit_fold(lquery, q, sizeof q);
    pockit_fold(a ? a : "", t, sizeof t);
    if (strstr(t, q)) return 1;
    pockit_fold(b ? b : "", t, sizeof t);
    return strstr(t, q) != NULL;
}

static void build_lib_rows(void)
{
    nlrows = 0;
    for (int k = 0; k < ncloud; k++) {
        NubeBook *nb = &shelf[cloud_rows[k]];
        char title[300];
        pretty_name(nb->name, title, sizeof title);
        int ok = lfilter == LF_ALL || (lfilter == LF_CLOUD && !shelf_here(nb->name));
        if (ok && matches(title, nb->name)) lrows[nlrows++] = -(k + 1);
    }
    for (int i = 0; i < nbooks; i++) {
        Book *b = &books[i];
        int ok = lfilter == LF_ALL
              || (lfilter == LF_READING && !b->gone && !b->done && b->progress > 0)
              || (lfilter == LF_DONE && b->done)
              || (lfilter == LF_CLOUD && b->gone && in_shelf(b->shelf));
        if (ok && matches(b->title, b->author)) lrows[nlrows++] = i;
    }
}

/* un recuadro con texto: los filtros y los botones de las filas */
static void pill(int x, int y, int w, int h, const char *text, int on)
{
    if (on) FillArea(x, y, w, h, BLACK);
    else { DrawRect(x, y, w, h, BLACK); DrawRect(x + 1, y + 1, w - 2, h - 2, BLACK); }
    SetFont(f_small, on ? WHITE : BLACK);
    DrawTextRect(x, y, w, h, text, ALIGN_CENTER | VALIGN_MIDDLE | DOTS);
}

static int cats_load(void);
static int lcat_x, lcat_w;
static void cat_start(void);
static void draw_lib_bar(void)
{
    /* buscar: arriba a la derecha, junto al título */
    char search[160];
    SetFont(f_small, BLACK);
    if (lquery[0]) snprintf(search, sizeof search, "«%s»  ×", lquery); else snprintf(search, sizeof search, "%s", T("Buscar"));
    int ws = StringWidth(search) + 48;
    if (ws < 170) ws = 170;
    if (ws > (W - 2 * M) / 2) ws = (W - 2 * M) / 2;
    lchip_x[LF_COUNT] = W - M - ws; lchip_w[LF_COUNT] = ws;
    pill(W - M - ws, 104, ws, 62, search, lquery[0] != 0);
    /* tus catálogos OPDS, si la web dejó alguno */
    lcat_w = 0;
    if (cats_load() > 0) {
        SetFont(f_small, BLACK);
        lcat_w = StringWidth(T("Catálogos")) + 48;
        if (lcat_w < 170) lcat_w = 170;
        lcat_x = W - M - ws - 16 - lcat_w;
        pill(lcat_x, 104, lcat_w, 62, T("Catálogos"), 0);
    }
    /* filtros: todos del mismo ancho; si el texto no cabe, letra menor */
    int y = TOP + 2, h = 56, gap = 12, w = (W - 2 * M - gap * (LF_COUNT - 1)) / LF_COUNT;
    for (int i = 0; i < LF_COUNT; i++) {
        int x = M + i * (w + gap), on = i == lfilter;
        lchip_x[i] = x; lchip_w[i] = w;
        if (on) FillArea(x, y, w, h, BLACK);
        else { DrawRect(x, y, w, h, BLACK); DrawRect(x + 1, y + 1, w - 2, h - 2, BLACK); }
        fit_font(f_small, f_tiny, on ? WHITE : BLACK, T(LF_NAMES[i]), w - 16);
        DrawTextRect(x, y, w, h, T(LF_NAMES[i]), ALIGN_CENTER | VALIGN_MIDDLE | DOTS);
    }
}

static void draw(void);
static void on_search(char *text)
{
    snprintf(lquery, sizeof lquery, "%s", text ? text : "");
    page_of[LIBROS] = 0;
    draw();
}

/* triángulo hacia abajo: «aquí se despliega algo» */
static void caret(int x, int y, int s)
{
    for (int i = 0; i < s; i++) DrawLine(x + i, y + i, x + 2 * s - i, y + i, BLACK);
}

/* El botón de las acciones del archivo: dice dónde está el libro y se despliega al tocarlo */
static void file_button(int x, int y, int w, int h, const char *text)
{
    DrawRect(x, y, w, h, BLACK);
    DrawRect(x + 1, y + 1, w - 2, h - 2, BLACK);
    SetFont(f_small, BLACK);
    DrawTextRect(x + 18, y, w - 64, h, text, ALIGN_LEFT | VALIGN_MIDDLE | DOTS);
    caret(x + w - 40, y + h / 2 - 5, 11);
}

static void draw_libros(void)
{
    if (!shelf_loaded) load_shelf();
    build_lib_rows();
    char sub[120];
    if (ncloud) snprintf(sub, sizeof sub, T("%d en el lector y %d en tu Dropbox. Toca uno para verlo."), nbooks, ncloud);
    else snprintf(sub, sizeof sub, T("%d libros, del último abierto al primero. Toca uno para verlo."), nbooks);
    header(T("Libros"), sub);
    draw_lib_bar();
    int per = libros_rows(), from = page_of[LIBROS] * per;
    int y = LIB_TOP;
    if (!nlrows) { SetFont(f_body, SOFT); DrawTextRect(M, y + 20, W - 2 * M, 100, lquery[0] ? T("Ningún libro coincide con tu búsqueda.") : T("Aquí no hay ningún libro."), ALIGN_LEFT); }
    for (int r = from; r < nlrows && r < from + per; r++, y += BOOK_ROW) {
        int tx = M + 140, tw = W - M - tx;
        char info[200], when[40];
        if (lrows[r] < 0) {   /* de tu Dropbox, aún no en la biblioteca */
            NubeBook *nb = &shelf[cloud_rows[-lrows[r] - 1]];
            char title[300], size[24];
            pretty_name(nb->name, title, sizeof title);
            Book tmp = { 0 };
            tmp.title = title;
            tmp.cover = "";
            cover(&tmp, M, y, 110, 165);
            SetFont(f_bold, BLACK);
            DrawTextRect(tx, y, tw, 50, title, ALIGN_LEFT | DOTS);
            mb(nb->size, size, sizeof size);
            SetFont(f_small, SOFT);
            DrawTextRect(tx, y + 50, tw, 40, size, ALIGN_LEFT | DOTS);
            file_button(tx, y + 104, tw < 520 ? tw : 520, 58, shelf_here(nb->name) ? T("Descargado") : T("En Dropbox, sin descargar"));
            DrawLine(M, y + BOOK_ROW - 18, W - M, y + BOOK_ROW - 18, LINE);
            continue;
        }
        Book *b = &books[lrows[r]];
        cover(b, M, y, 110, 165);
        SetFont(f_bold, BLACK);
        DrawTextRect(tx, y, tw, 50, b->title, ALIGN_LEFT | DOTS);
        SetFont(f_small, SOFT);
        DrawTextRect(tx, y + 50, tw, 40, b->author[0] ? b->author : " ", ALIGN_LEFT | DOTS);
        ago(b->opened, when, sizeof when);
        int cloud = in_shelf(b->shelf);
        if (b->gone) snprintf(info, sizeof info, cloud ? T("En Dropbox, sin descargar") : T("Ya no está en el lector"));
        else if (b->done) snprintf(info, sizeof info, T("Terminado  ·  %s"), when);
        else if (b->progress > 0) snprintf(info, sizeof info, "%d %%  ·  %s", (int)(b->progress * 100 + 0.5), when);
        else snprintf(info, sizeof info, T("Sin empezar"));
        if (cloud && !b->gone) strncat(info, T("  ·  en Dropbox"), sizeof info - strlen(info) - 1);
        if (b->marks) { char m[40]; snprintf(m, sizeof m, T("  ·  %d subrayado%s"), b->marks, b->marks == 1 ? "" : "s"); strncat(info, m, sizeof info - strlen(info) - 1); }
        if (b->words) { char m[40]; snprintf(m, sizeof m, T("  ·  %d palabra%s"), b->words, b->words == 1 ? "" : "s"); strncat(info, m, sizeof info - strlen(info) - 1); }
        if (b->progress > 0) bar(tx, y + 104, tw, 10, b->done ? 1 : b->progress);
        DrawTextRect(tx, y + 126, tw, 40, info, ALIGN_LEFT | DOTS);
        DrawLine(M, y + BOOK_ROW - 18, W - M, y + BOOK_ROW - 18, LINE);
    }
    int pages = (nlrows + per - 1) / per;
    last_page_end = page_of[LIBROS] + 1 >= pages;
    pager(page_of[LIBROS], pages ? pages : 1);
}

/* ---- qué hacer con el archivo de un libro de tu biblioteca de Dropbox ---- */
static char act_name[300], act_title[300];
static void reload_all(void);
static void busy(const char *msg);
static void bib_log(const char *fmt, const char *a, int n);
static void draw(void);

static void get_file(void)
{
    char msg[400], err[300];
    snprintf(msg, sizeof msg, T("Bajando «%s»…"), act_title);
    busy(msg);
    if (!nube_book_get(act_name, err, sizeof err)) { draw(); Message(ICON_WARNING, "Dropbox", err, 4000); return; }
    int scanned = pockit_books_index(busy);   /* a la biblioteca del lector */
    pockit_shelf_report();
    reload_all();
    draw();
    if (scanned) FullUpdate();
    snprintf(msg, sizeof msg, T("«%s» ya está en tu biblioteca."), act_title);
    Message(ICON_INFORMATION, "Pockit", msg, 3000);
}

static void remove_here(void)
{
    char p[1100], to[1200];
    shelf_local(act_name, p, sizeof p);
    if (in_shelf(act_name)) remove(p);   /* sigue en Dropbox */
    else {   /* no está en ningún otro sitio: a la papelera de Pockit, por si acaso */
        snprintf(to, sizeof to, FLASHDIR "/system/config/pockit/papelera/%ld", (long)time(NULL));
        mkdir(FLASHDIR "/system/config/pockit/papelera", 0755);
        mkdir(to, 0755);
        snprintf(to + strlen(to), sizeof to - strlen(to), "/%s", strrchr(act_name, '/') ? strrchr(act_name, '/') + 1 : act_name);
        if (rename(p, to)) remove(p);
    }
    pockit_books_scan();   /* que la biblioteca del lector lo olvide */
    pockit_shelf_report();
    reload_all();
    draw();
}

static void confirm_delete(int button)
{
    if (button != 1) { draw(); return; }
    char err[300];
    busy(T("Borrando de Dropbox…"));
    int ok = nube_book_delete(act_name, err, sizeof err);
    reload_all();
    draw();
    if (!ok) Message(ICON_WARNING, "Dropbox", err, 4000);
}
static void delete_remote(void)
{
    char msg[600];
    snprintf(msg, sizeof msg, shelf_here(act_name) ? T("¿Borrar «%s» de tu Dropbox? En este lector sigue estando.")
                                                   : T("¿Borrar «%s» de tu Dropbox? No está descargado en este lector."), act_title);
    Dialog(ICON_QUESTION, "Dropbox", msg, T("Borrar"), T("Cancelar"), confirm_delete);
}

static void confirm_remove(int button) { if (button == 1) remove_here(); else draw(); }

/* las opciones según dónde está: [descargar o abrir] [quitar del lector] [borrar de Dropbox] */
static int opt_kind[3], nopt;
enum { O_GET, O_OPEN, O_REMOVE, O_DELETE, O_CANCEL };
static void on_option(int button)
{
    int k = button >= 1 && button <= nopt ? opt_kind[button - 1] : O_CANCEL;
    switch (k) {
    case O_GET: get_file(); break;
    case O_REMOVE:
        if (in_shelf(act_name)) remove_here();
        else {
            char msg[600];
            snprintf(msg, sizeof msg, T("«%s» no está en tu Dropbox: si lo quitas, ya no lo tendrás en ningún sitio."), act_title);
            Dialog(ICON_QUESTION, "Pockit", msg, T("Quitar"), T("Cancelar"), confirm_remove);
        }
        break;
    case O_DELETE: delete_remote(); break;
    default: draw();
    }
}

static imenu fmenu[6];
static char fmenu_head[340];
static void on_menu(int index)
{
    if (index >= 1 && index <= 4) on_option(index);
    else draw();   /* tocar fuera del menú: nada */
}

/* Un menú junto al libro: se cierra tocando fuera, sin tener que elegir nada. */
static void file_options(const char *name, const char *title, int x, int y)
{
    snprintf(act_name, sizeof act_name, "%s", name);
    snprintf(act_title, sizeof act_title, "%s", title);
    int here = shelf_here(name), cloud = in_shelf(name);
    static const char *LBL[] = { "Descargar", "Abrir", "Quitar del lector", "Borrar de Dropbox", "Cancelar" };
    nopt = 0;
    if (!here) opt_kind[nopt++] = O_GET;
    else opt_kind[nopt++] = O_REMOVE;
    if (cloud) opt_kind[nopt++] = O_DELETE;
    snprintf(fmenu_head, sizeof fmenu_head, "%s", here && cloud ? T("En este lector y en tu Dropbox") : here ? T("Solo en este lector") : T("En tu Dropbox, sin descargar"));
    int k = 0;
    fmenu[k++] = (imenu){ ITEM_HEADER, 0, fmenu_head, NULL };
    for (int i = 0; i < nopt; i++) fmenu[k++] = (imenu){ ITEM_ACTIVE, (short)(i + 1), (char *)T(LBL[opt_kind[i]]), NULL };
    fmenu[k] = (imenu){ 0, 0, NULL, NULL };
    OpenMenu(fmenu, 0, x < W / 2 ? x : W / 2, y, on_menu);
}

/* Lista de subrayados o palabras con alto variable. book: solo los de ese libro (o NULL).
 * Devuelve si la página llega al final. */
static int ml_n, ml_idx[64], ml_y0[64], ml_y1[64];
static const char *(*ml_extra)(const char *quote);   /* explicación guardada de un subrayado, si la hay */

static int draw_mark_list(int words, const char *book, int target, int first_y0, int y0, int bottom)
{
    ml_n = 0;
    int pg = 0, y = first_y0, w = W - 2 * M, i = 0;
    for (; i < nmarks; i++) {
        Mark *m = &marks[i];
        if (m->word != words || (book && strcmp(m->book, book)) || (words && vstate[i] == 'q')) continue;
        char head[600];
        int h1, h2 = 44, h3 = 0;
        if (words) {
            snprintf(head, sizeof head, "%s", m->text);
            SetFont(f_bold, BLACK); h1 = TextRectHeight(w, head, 0);
            SetFont(f_small, SOFT); h2 = m->note && m->note[0] ? TextRectHeight(w, m->note, 0) : 0;
            if (h2 > 140) h2 = 140;
        } else {
            snprintf(head, sizeof head, "«%s»", m->text);
            SetFont(f_ital, BLACK); h1 = TextRectHeight(w, head, 0);
            if (book) h2 = 0;
            if (m->note && m->note[0]) { SetFont(f_body, BLACK); h3 = TextRectHeight(w - 30, m->note, 0) + 10; }
        }
        const char *ex = !words && ml_extra ? ml_extra(m->text) : NULL;
        int h4 = 0;
        if (ex) { SetFont(f_ital, SOFT); h4 = TextRectHeight(w - 30, ex, 0) + 14; }
        int need = h1 + h2 + h3 + h4 + 50;
        if (need > bottom - y0) need = bottom - y0;
        if (y + need > bottom && y > (pg == 0 ? first_y0 : y0)) { if (pg == target) break; pg++; y = y0; }
        if (pg == target) {
            if (words) {
                SetFont(f_bold, BLACK); DrawTextRect(M, y, w, h1, head, ALIGN_LEFT);
                if (h2) { SetFont(f_small, SOFT); DrawTextRect(M, y + h1 + 4, w, h2, m->note, ALIGN_LEFT | DOTS); }
            } else {
                SetFont(f_ital, BLACK); DrawTextRect(M, y, w, h1 > bottom - y ? bottom - y : h1, head, ALIGN_LEFT | DOTS);
                if (h2) { SetFont(f_small, SOFT); DrawTextRect(M, y + h1 + 6, w, 40, m->book, ALIGN_LEFT | DOTS); }
                if (h3) { FillArea(M, y + h1 + h2 + 8, 5, h3 - 10, SOFT); SetFont(f_body, BLACK); DrawTextRect(M + 30, y + h1 + h2 + 8, w - 30, h3 - 10, m->note, ALIGN_LEFT); }
                if (h4) { SetFont(f_ital, SOFT); DrawTextRect(M + 30, y + h1 + h2 + h3 + 10, w - 30, h4 - 14, ex, ALIGN_LEFT); }
            }
            if (ml_n < 64) { ml_idx[ml_n] = i; ml_y0[ml_n] = y; ml_y1[ml_n] = y + need; ml_n++; }
            DrawLine(M, y + need - 24, W - M, y + need - 24, LINE);
        }
        y += need;
    }
    return i >= nmarks;
}

static void draw_subrayados(void)
{
    char sub[80];
    snprintf(sub, sizeof sub, T("%d subrayados, del más reciente"), nmarks - nwords);
    header(T("Subrayados"), sub);
    if (nmarks - nwords == 0) {
        SetFont(f_body, SOFT);
        DrawTextRect(M, 400, W - 2 * M, 300, T("Aún no has subrayado nada."), ALIGN_CENTER);
        last_page_end = 1;
        return;
    }
    last_page_end = draw_mark_list(0, NULL, page_of[SUBRAYADOS], TOP, TOP, H - TABS_H - PAGER_H - 10);
    pager(page_of[SUBRAYADOS], last_page_end ? page_of[SUBRAYADOS] + 1 : page_of[SUBRAYADOS] + 2);
}

/* ---------- Palabras: tarjetas de vocabulario ---------- */
static int vocab_list[MAX_MARKS], nvocab, nlearned, npending;

static void build_vocab(void)
{
    nvocab = nlearned = npending = 0;
    for (int i = 0; i < nmarks; i++) {
        if (!marks[i].word || vstate[i] == 'q') continue;
        if (vstate[i] == 'a') nlearned++; else npending++;
        if ((vfilter == 1) == (vstate[i] == 'a')) vocab_list[nvocab++] = i;
    }
    if (card >= nvocab) card = nvocab ? nvocab - 1 : 0;
}

/* La definición del diccionario llega en un solo párrafo: cada acepción («2. …») y cada
 * subapartado («a) …») va a su línea. */
static void format_definition(const char *in, char *out, size_t n)
{
    size_t j = 0;
    for (const char *p = in; *p && j + 4 < n; p++) {
        int acep = p > in && p[-1] == ' ' && p[0] >= '1' && p[0] <= '9' && (p[1] == '.' || (p[1] >= '0' && p[1] <= '9' && p[2] == '.'));
        int sub = p > in && p[-1] == ' ' && p[0] >= 'a' && p[0] <= 'h' && p[1] == ')';
        int etim = p > in && !strncmp(p, "Etimología", 11);
        if ((acep || etim) && j) { while (j && out[j - 1] == ' ') j--; out[j++] = '\n'; }
        if (sub && j) { while (j && out[j - 1] == ' ') j--; out[j++] = '\n'; out[j++] = ' '; out[j++] = ' '; out[j++] = ' '; }
        out[j++] = *p;
    }
    out[j] = 0;
}

#define CARD_TOP (TOP + 60)
static int card_bottom(void) { return H - TABS_H - 220; }

#define VROW 128
#define VLIST_TOP TOP
static int vlist_rows(void) { return (H - TABS_H - PAGER_H - VLIST_TOP) / VROW; }

static void draw_palabras(void)
{
    build_vocab();
    char sub[120];
    snprintf(sub, sizeof sub, T("%d por aprender  ·  %d aprendida%s"), npending, nlearned, nlearned == 1 ? "" : "s");
    if (vcards) { SetFont(f_head, BLACK); DrawString(M - 20, 42, T("‹ Lista")); SetFont(f_small, SOFT); DrawTextRect(M, 186, W - 2 * M, 40, sub, ALIGN_LEFT | DOTS); }
    else header(T("Palabras"), sub);
    /* filtro */
    static const char *fl[] = { "Por aprender", "Aprendidas" };
    for (int i = 0; i < 2; i++) {
        int x = W - M - 2 * 230 + i * 230, on = i == vfilter;
        if (on) FillArea(x, 40, 220, 64, BLACK); else DrawRect(x, 40, 220, 64, LINE);
        SetFont(f_small, on ? WHITE : BLACK);
        DrawTextRect(x, 40, 220, 64, T(fl[i]), ALIGN_CENTER | VALIGN_MIDDLE);
    }
    if (!nvocab) {
        SetFont(f_body, SOFT);
        DrawTextRect(M, 450, W - 2 * M, 400, vfilter ? T("Aún no has marcado ninguna como aprendida.") :
                     nwords ? T("¡Las has aprendido todas!") : T("Busca una palabra en el diccionario mientras lees y pulsa «Guardar en notas»."), ALIGN_CENTER);
        last_page_end = 1;
        return;
    }
    if (!vcards) {   /* todas de un vistazo; al tocar una se abre su tarjeta */
        int per = vlist_rows(), from = page_of[PALABRAS] * per, y = VLIST_TOP;
        for (int k = from; k < nvocab && k < from + per; k++, y += VROW) {
            Mark *m = &marks[vocab_list[k]];
            SetFont(f_bold, BLACK);
            DrawTextRect(M, y + 4, W - 2 * M, 48, m->text, ALIGN_LEFT | DOTS);
            static char def[1600];
            format_definition(m->note ? m->note : "", def, sizeof def);
            for (char *q = def; *q; q++) if (*q == '\n') *q = ' ';
            SetFont(f_small, SOFT);
            DrawTextRect(M, y + 56, W - 2 * M, 40, def[0] ? def : m->book, ALIGN_LEFT | DOTS);
            DrawLine(M, y + VROW - 14, W - M, y + VROW - 14, LINE);
        }
        int pages = (nvocab + per - 1) / per;
        last_page_end = page_of[PALABRAS] + 1 >= pages;
        pager(page_of[PALABRAS], pages);
        return;
    }
    Mark *m = &marks[vocab_list[card]];
    int x0 = M, x1 = W - M, y0 = CARD_TOP, y1 = card_bottom(), iw = x1 - x0 - 100;
    for (int i = 0; i < 3; i++) DrawRect(x0 + i, y0 + i, x1 - x0 - 2 * i, y1 - y0 - 2 * i, BLACK);
    char cnt[40];
    snprintf(cnt, sizeof cnt, "%d / %d", card + 1, nvocab);
    SetFont(f_small, SOFT);
    DrawTextRect(x0, y0 + 20, x1 - x0 - 30, 40, cnt, ALIGN_RIGHT);
    if (!card_back) {
        SetFont(f_huge, BLACK);
        DrawTextRect(x0 + 50, y0 + 120, iw, 120, m->text, ALIGN_CENTER | VALIGN_MIDDLE);
        if (m->extra && m->extra[0]) {
            char ctx[900];
            snprintf(ctx, sizeof ctx, "«%s»", m->extra);
            SetFont(f_ital, BLACK);
            DrawTextRect(x0 + 50, y0 + 290, iw, y1 - y0 - 450, ctx, ALIGN_CENTER | DOTS);
        }
        SetFont(f_small, SOFT);
        DrawTextRect(x0 + 50, y1 - 150, iw, 40, m->book, ALIGN_CENTER | DOTS);
        DrawTextRect(x0 + 50, y1 - 90, iw, 40, T("Toca la tarjeta para ver el significado"), ALIGN_CENTER);
    } else {
        SetFont(f_title, BLACK);
        DrawTextRect(x0 + 50, y0 + 60, iw, 80, m->text, ALIGN_LEFT | VALIGN_MIDDLE);
        static char def[1600];
        format_definition(m->note ? m->note : "", def, sizeof def);
        SetFont(f_body, BLACK);
        DrawTextRect(x0 + 50, y0 + 170, iw, y1 - y0 - 230, def[0] ? def : T("Sin definición guardada."), ALIGN_LEFT | DOTS);
    }
    /* acciones */
    int by = y1 + 40, bw = (W - 2 * M - 3 * 20) / 4;
    const char *labels[] = { "‹", vfilter ? "Por aprender" : "Aprendida", "Quitar", "›" };
    for (int i = 0; i < 4; i++) {
        int x = M + i * (bw + 20);
        int dis = (i == 0 && card == 0) || (i == 3 && card + 1 >= nvocab);
        DrawRect(x, by, bw, 100, dis ? LINE : BLACK);
        DrawRect(x + 1, by + 1, bw - 2, 98, dis ? LINE : BLACK);
        if (i == 0 || i == 3) SetFont(f_title, dis ? LINE : BLACK);
        else fit_font(f_body, f_small, dis ? LINE : BLACK, T(labels[i]), bw - 12);
        DrawTextRect(x, by, bw, 100, T(labels[i]), ALIGN_CENTER | VALIGN_MIDDLE);
    }
    last_page_end = 1;
}

static void palabras_tap(int x, int y)
{
    if (y >= 40 && y <= 104 && x > W - M - 2 * 230) { int f = (x - (W - M - 2 * 230)) / 230; if (f != vfilter) { vfilter = f; card = 0; card_back = 0; page_of[PALABRAS] = 0; } return; }
    if (vcards && y < 110 && x < W / 3) { vcards = 0; page_of[PALABRAS] = card / vlist_rows(); return; }
    if (!nvocab) return;
    if (!vcards) {
        if (y > H - TABS_H - PAGER_H) { if (x > W / 2 && !last_page_end) page_of[PALABRAS]++; else if (x <= W / 2 && page_of[PALABRAS] > 0) page_of[PALABRAS]--; return; }
        int k = page_of[PALABRAS] * vlist_rows() + (y - VLIST_TOP) / VROW;
        if (y >= VLIST_TOP && k < nvocab) { card = k; card_back = 0; vcards = 1; }
        return;
    }
    if (y >= CARD_TOP && y <= card_bottom()) { card_back = !card_back; return; }
    int by = card_bottom() + 40, bw = (W - 2 * M - 3 * 20) / 4;
    if (y < by || y > by + 100) return;
    int b = (x - M) / (bw + 20);
    int idx = vocab_list[card];
    if (b == 0 && card > 0) { card--; card_back = 0; }
    else if (b == 3 && card + 1 < nvocab) { card++; card_back = 0; }
    else if (b == 1) { vstate[idx] = vfilter ? '-' : 'a'; save_vocab(); card_back = 0; }
    else if (b == 2) { vstate[idx] = 'q'; save_vocab(); card_back = 0; }
}

/* ---------- ficha de un libro ----------
 *
 * Tres pestañas y ningún botón de IA:
 *  - Dónde voy: lo último que leíste y, si Pockit AI lo resumió, la historia hasta aquí.
 *  - Personajes: los nombres que más salen hasta donde vas (epub.h), con quién y dónde
 *    aparecen; los lugares y las cosas van aparte. Toca uno para ver dónde sale.
 *  - Notas: las notas del Cuaderno con la etiqueta del libro (#niebla) y tus subrayados.
 * Pockit AI lee todo esto y lo completa (resúmenes y quién es quién, en Libros/<etiqueta>/);
 * Lectura solo lo enseña. Nada pasa de tu posición: sin destripes.
 */
static void draw(void);
enum { D_DONDE, D_PERSONAJES, D_NOTAS, D_COUNT };
static const char *DTABS[] = { "Dónde voy", "Personajes", "Notas" };
static int dtab;
static EpBook eb;
static int eb_for = -1, eb_state;   /* libro cargado; 0 bien, 1 DRM, -1 no se puede leer */
static long readpos;
static int ai_on;                   /* hay clave: se puede sugerir preguntárselo a Pockit AI */
#define D_TABS_Y 365
#define D_TOP 465
static int d_bottom(void) { return H - PAGER_H - 10; }

static int is_epub(const char *path) { size_t l = strlen(path); return l > 5 && !strcasecmp(path + l - 5, ".epub"); }

static void busy(const char *msg)
{
    int y = H / 2 - 80;
    FillArea(M, y, W - 2 * M, 160, WHITE);
    for (int i = 0; i < 3; i++) DrawRect(M + i, y + i, W - 2 * M - 2 * i, 160 - 2 * i, BLACK);
    SetFont(f_body, BLACK);
    DrawTextRect(M + 30, y, W - 2 * M - 60, 160, msg, ALIGN_CENTER | VALIGN_MIDDLE);
    PartialUpdate(M, y, W - 2 * M, 160);
}

/* Carga el texto del libro de la ficha (de la caché, si está). */
static void ensure_book(void)
{
    if (eb_for == detail) return;
    ep_free(&eb);
    eb_for = detail;
    readpos = 0;
    Book *b = &books[detail];
    if (b->gone || !is_epub(b->path)) { eb_state = -1; return; }
    busy(T("Preparando el libro…"));
    eb_state = ep_load(&eb, b->path);
    if (eb_state == 0) {
        pockit_book_adopt(b->title, eb.dir);
        readpos = ep_position(&eb, b->position, b->done ? 1.0 : b->progress > 0 ? b->progress : 0);
    }
}

/* Libros/<etiqueta>/<name>: lo que Pockit sabe del libro */
static void mem_path(char *out, size_t n, const char *name)
{
    char dir[800];
    pockit_book_dir(books[detail].title, dir, sizeof dir);
    snprintf(out, n, "%s/%s", dir, name);
}

/* «hasta aquí», gris y en un recuadro: lo que no se puede hacer y por qué */
static int hint_box(int y, const char *text)
{
    SetFont(f_body, SOFT);
    int h = TextRectHeight(W - 2 * M - 60, text, 0) + 40;
    DrawRect(M, y, W - 2 * M, h, LINE);
    DrawTextRect(M + 30, y + 20, W - 2 * M - 60, h - 40, text, ALIGN_LEFT);
    return y + h + 24;
}

/* una pista en gris, sin recuadro */
static int hint(int y, const char *text)
{
    SetFont(f_small, SOFT);
    int h = TextRectHeight(W - 2 * M, text, 0);
    DrawTextRect(M, y, W - 2 * M, h, text, ALIGN_LEFT);
    return y + h + 30;
}

/* ---- Dónde voy ---- */
typedef struct { long start, end; char *text; } Tramo;
static Tramo tramos[400];
static int ntramos;

static void free_tramos(void) { for (int i = 0; i < ntramos; i++) free(tramos[i].text); ntramos = 0; }

static void load_tramos(void)
{
    free_tramos();
    char p[900], *buf = malloc(8192);
    mem_path(p, sizeof p, "tramos.tsv");
    FILE *f = fopen(p, "r");
    while (f && ntramos < 400 && fgets(buf, 8192, f)) {
        char *t1 = strchr(buf, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        t2[strcspn(t2, "\n")] = 0;
        if (!strcmp(t2 + 1, "—")) continue;   /* tramos sin historia (créditos, portadillas) */
        Tramo *t = &tramos[ntramos++];
        t->start = atol(buf); t->end = atol(t1 + 1);
        t->text = strdup(t2 + 1);
        for (char *q = t->text, *o = t->text; ; q++) {   /* \n escapado */
            if (q[0] == '\\' && q[1] == 'n') { *o++ = '\n'; q++; } else { *o++ = *q; if (!*q) break; }
        }
    }
    if (f) fclose(f);
    free(buf);
    for (int i = 1; i < ntramos; i++)   /* por dónde empiezan: «lo último» puede resumirse antes que lo de antes */
        for (int j = i; j > 0 && tramos[j].start < tramos[j - 1].start; j--) { Tramo t = tramos[j]; tramos[j] = tramos[j - 1]; tramos[j - 1] = t; }
}

static void draw_donde(int y)
{
    Book *b = &books[detail];
    load_tramos();
    int bottom = d_bottom();
    if (detail_page == 0) {
        if (eb_state == 0) {
            int ci = ep_chapter_at(&eb, readpos);
            char line[400];
            if (eb.ch[ci].title[0] && strlen(eb.ch[ci].title) < 70) snprintf(line, sizeof line, T("Vas por «%s» · %d %% del libro"), eb.ch[ci].title, (int)(100.0 * readpos / (eb.len ? eb.len : 1) + 0.5));
            else snprintf(line, sizeof line, T("Llevas el %d %% del libro"), (int)(100.0 * readpos / (eb.len ? eb.len : 1) + 0.5));
            SetFont(f_small, SOFT);
            DrawTextRect(M, y, W - 2 * M, 40, line, ALIGN_LEFT | DOTS);
            y += 50;
            SetFont(f_bold, BLACK);
            DrawString(M, y, T("Lo último que leíste"));
            y += 56;
            long s = readpos > 520 ? readpos - 520 : 0;
            while (s > 0 && eb.text[s - 1] != '\n' && readpos - s < 900) s--;
            static char last[1100];
            snprintf(last, sizeof last, "%.*s", (int)(readpos - s), eb.text + s);
            for (char *q = last; *q; q++) if (*q == '\n') *q = ' ';
            SetFont(f_ital, BLACK);
            int h = TextRectHeight(W - 2 * M - 30, last, 0);
            if (h > 300) h = 300;
            FillArea(M, y, 6, h, SOFT);
            DrawTextRect(M + 30, y, W - 2 * M - 30, h, last[0] ? last : T("Aún no has empezado."), ALIGN_LEFT | DOTS);
            y += h + 40;
        } else {
            y = hint_box(y, b->gone ? T("Este libro ya no está en el lector. Pockit conserva lo que guardó de él, tus subrayados y tus notas.")
                          : eb_state == 1 ? T("Este libro tiene DRM (por ejemplo, un préstamo de la biblioteca): su texto está cifrado y no se puede leer.")
                                          : T("«Dónde voy» y «Personajes» leen el texto de los libros en ePub, y este está en otro formato."));
        }
        if (!ntramos) {
            if (ai_on && eb_state == 0) hint(y, T("¿Se te ha olvidado algo? Pídele a Pockit AI «Recuérdame qué ha pasado» y el resumen se quedará aquí."));
            last_page_end = 1;
            return;
        }
        SetFont(f_bold, BLACK);
        DrawString(M, y, T("La historia hasta aquí"));
        y += 60;
    }
    /* los resúmenes guardados, en orden; cada uno con el capítulo donde empieza */
    MdCtx c = { f_body, f_bold, f_ital, f_ital, f_bold, f_bold, f_body, M, W - M, 0, bottom, 46, 12, 0, SOFT };
    int pg = 0, top0 = detail_page == 0 ? y : D_TOP, yy = top0, i = 0;
    for (; i < ntramos; i++) {
        char head[300];
        snprintf(head, sizeof head, T("Parte %d"), i + 1);
        if (eb_state == 0 && tramos[i].start < eb.len) {
            int chi = ep_chapter_at(&eb, tramos[i].start);
            for (int k = chi; k < eb.nch && eb.ch[k].start < tramos[i].end; k++)   /* el primer capítulo de verdad del tramo */
                if (!ep_is_toc(&eb.ch[k]) && eb.ch[k].len >= 400) { chi = k; break; }
            if (eb.ch[chi].title[0]) snprintf(head, sizeof head, "%s", eb.ch[chi].title);
        }
        c.top = 0; c.scroll_row = 0;
        int need = (md_flow(&c, tramos[i].text, M, 0, BLACK, 0, 0, NULL) + 1) * 46 + 60;   /* medir */
        if (yy + need > bottom && yy > (pg == 0 ? top0 : D_TOP)) { if (pg == detail_page) break; pg++; yy = D_TOP; }
        if (pg == detail_page) {
            SetFont(f_smallb, SOFT);
            DrawTextRect(M, yy, W - 2 * M, 36, head, ALIGN_LEFT | DOTS);
            c.top = yy + 30; c.scroll_row = 0; c.bottom = bottom;
            md_flow(&c, tramos[i].text, M, 0, BLACK, 0, 1, NULL);
        }
        yy += need;
    }
    last_page_end = i >= ntramos;
}

/* ---- Personajes ---- */
typedef struct { char name[64], kind[24], desc[220]; } Saved;   /* lo que guardó Pockit AI */
static EpPerson people[40];
static int npeople = -1, people_for = -1;
static long people_pos = -1;
static Saved saved[200];
static int nsaved;
typedef struct { int det, sav; } PRow;   /* una fila: un nombre encontrado (det) o uno guardado (sav) */
static PRow prow[240];
static int nprow, p_open = -1;
static long p_offs[300];                 /* dónde sale el nombre abierto */
static int p_nfrag, p_frag, frag_y = -1;  /* cuántas veces, cuál se ve y dónde están sus flechas */
static char others[1600];               /* «París, Pekín, Historia» */
static int p_n, p_idx[40], p_y0[40], p_y1[40];

/* ¿Es el mismo nombre? «Sancho» vale por «Sancho Panza» */
static int same_name(const char *a, const char *b)
{
    char x[200], y[200];
    pockit_fold(a, x, sizeof x);
    pockit_fold(b, y, sizeof y);
    size_t lx = strlen(x), ly = strlen(y);
    if (!strcmp(x, y)) return 1;
    if (lx < ly) return !strncmp(x, y, lx) && y[lx] == ' ';
    return !strncmp(x, y, ly) && x[ly] == ' ';
}

/* ¿Ha salido ya hasta donde vas? (sin el texto del libro no se puede saber: se enseña) */
static int reached(const char *name)
{
    long o;
    if (eb_state != 0 || ep_mentions(&eb, name, readpos, &o, 1)) return 1;
    char first[64];
    snprintf(first, sizeof first, "%.*s", (int)strcspn(name, " "), name);
    return strlen(first) >= 4 && strcmp(first, name) && ep_mentions(&eb, first, readpos, &o, 1);
}

static Saved *saved_for(const char *name) { for (int i = 0; i < nsaved; i++) if (same_name(saved[i].name, name)) return &saved[i]; return NULL; }

static void add_other(const char *name)
{
    size_t l = strlen(others);
    if (strstr(others, name)) return;
    snprintf(others + l, sizeof others - l, "%s%s", l ? ", " : "", name);
}

static void load_people(void)
{
    if (people_for != detail) { npeople = -1; people_for = detail; p_open = -1; }
    if (eb_state != 0) npeople = 0;
    else if (people_pos != readpos || npeople < 0) {
        busy(T("Buscando personajes…"));
        EpPerson tmp[60];
        int n = ep_people(&eb, readpos, tmp, 60);
        npeople = 0;
        const char *author = books[detail].author;
        for (int i = 0; i < n && npeople < 40; i++) if (!strstr(author, tmp[i].name)) people[npeople++] = tmp[i];
        people_pos = readpos;
    }
    nsaved = 0;
    char p[900], buf[600];
    mem_path(p, sizeof p, "personajes.tsv");
    FILE *f = fopen(p, "r");
    while (f && nsaved < 200 && fgets(buf, sizeof buf, f)) {
        char *t1 = strchr(buf, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        *t1 = *t2 = 0;
        t2[1 + strcspn(t2 + 1, "\n")] = 0;
        Saved *s = &saved[nsaved++];
        snprintf(s->name, sizeof s->name, "%s", buf); snprintf(s->kind, sizeof s->kind, "%s", t1 + 1); snprintf(s->desc, sizeof s->desc, "%.*s", (int)strcspn(t2 + 1, "\t"), t2 + 1);
    }
    if (f) fclose(f);
    /* filas: primero lo que encuentra el lector; lo que Pockit AI dice que es un lugar o una cosa, aparte */
    nprow = 0;
    others[0] = 0;
    for (int i = 0; i < npeople; i++) {
        Saved *s = saved_for(people[i].name);
        if (s ? strcmp(s->kind, "personaje") != 0 : people[i].kind != 0) { add_other(people[i].name); continue; }
        prow[nprow++] = (PRow){ i, -1 };
    }
    for (int k = 0; k < nsaved && nprow < 240; k++) {
        int found = 0;
        for (int i = 0; i < npeople; i++) if (same_name(saved[k].name, people[i].name)) found = 1;
        if (found || !reached(saved[k].name)) continue;   /* lo revisado de más adelante, cuando llegues */
        if (strcmp(saved[k].kind, "personaje")) add_other(saved[k].name);
        else prow[nprow++] = (PRow){ -1, k };
    }
}

/* Una fila: el nombre y, debajo, quién es (si se sabe) o cuánto sale. Abierta: con quién y dónde. */
static int person_row(int r, int y, int draw)
{
    PRow *pr = &prow[r];
    EpPerson *p = pr->det >= 0 ? &people[pr->det] : NULL;
    Saved *s = p ? saved_for(p->name) : &saved[pr->sav];
    const char *name = p ? p->name : s->name;
    int open = r == p_open, w = W - 2 * M, h = 50;
    char info[400] = "";
    if (p) {
        snprintf(info, sizeof info, T("%d menciones · desde «%s»"), open && p_nfrag ? p_nfrag : p->count, eb.ch[p->first_ch].title[0] ? eb.ch[p->first_ch].title : T("el principio"));
        if (open && p->nwith) {
            strncat(info, T(" · con "), sizeof info - strlen(info) - 1);
            for (int k = 0; k < p->nwith; k++) { if (k) strncat(info, ", ", sizeof info - strlen(info) - 1); strncat(info, people[p->with[k]].name, sizeof info - strlen(info) - 1); }
        }
    }
    if (draw) { SetFont(f_bold, BLACK); DrawTextRect(M, y, w, 46, name, ALIGN_LEFT | DOTS); }
    if (s && s->desc[0]) {
        SetFont(f_ital, BLACK);
        int dh = open ? TextRectHeight(w, s->desc, 0) : 44;
        if (draw) DrawTextRect(M, y + h, w, dh, s->desc, ALIGN_LEFT | DOTS);
        h += dh + 4;
    }
    if (info[0] && (open || !(s && s->desc[0]))) {
        SetFont(f_small, SOFT);
        int ih = open ? TextRectHeight(w, info, 0) : 38;
        if (draw) DrawTextRect(M, y + h, w, ih, info, ALIGN_LEFT | DOTS);
        h += ih + 4;
    }
    if (open && p && p_nfrag) {   /* una de las frases donde sale, del propio libro; con flechas para pasar a otra */
        char frag[700], q[720], nav[60];
        ep_sentence(&eb, p_offs[p_frag], frag, sizeof frag);
        snprintf(q, sizeof q, "«%s»", frag);
        SetFont(f_ital, SOFT);
        int ch = TextRectHeight(w - 30, q, 0);
        if (ch > 330) ch = 330;
        if (draw) { FillArea(M, y + h + 10, 5, ch, LINE); DrawTextRect(M + 30, y + h + 10, w - 30, ch, q, ALIGN_LEFT | DOTS); }
        h += ch + 24;
        if (p_nfrag > 1) {
            snprintf(nav, sizeof nav, T("%d de %d"), p_frag + 1, p_nfrag);
            if (draw) {
                SetFont(f_small, SOFT);
                DrawTextRect(M, y + h, w, 56, nav, ALIGN_CENTER | VALIGN_MIDDLE);
                SetFont(f_head, p_frag > 0 ? BLACK : LINE);
                DrawTextRect(M, y + h, w / 3, 56, T("‹ Antes"), ALIGN_LEFT | VALIGN_MIDDLE);
                SetFont(f_head, p_frag + 1 < p_nfrag ? BLACK : LINE);
                DrawTextRect(M + w - w / 3, y + h, w / 3, 56, T("Después ›"), ALIGN_RIGHT | VALIGN_MIDDLE);
                frag_y = y + h;
            }
            h += 60;
        }
    }
    h += 30;
    if (draw) DrawLine(M, y + h - 16, W - M, y + h - 16, LINE);
    return h;
}

static void draw_personajes(int y)
{
    int bottom = d_bottom();
    if (detail_page == 0) {
        if (eb_state != 0 && !nprow) { y = hint_box(y, books[detail].gone ? T("Este libro ya no está en el lector.") : eb_state == 1 ? T("Este libro tiene DRM: su texto no se puede leer.") : T("Esto funciona con libros en ePub, y este está en otro formato.")); last_page_end = 1; return; }
        if (!nprow && !others[0]) { hint_box(y, T("Aún no aparecen nombres que se repitan.")); last_page_end = 1; return; }
        int raw = 0;   /* nombres que nadie ha revisado aún */
        for (int r = 0; r < nprow; r++) if (prow[r].det >= 0 && !saved_for(people[prow[r].det].name)) raw++;
        y = hint(y, ai_on && raw ? T("Los nombres que más salen hasta donde vas. Toca uno para ver dónde aparece. Pídele a Pockit AI «Revisa los personajes» y separará los lugares y dirá quién es cada uno.")
                                 : T("Los nombres que más salen hasta donde vas, sin destripes. Toca uno para ver dónde aparece."));
    }
    p_n = 0;
    frag_y = -1;
    int pg = 0, top0 = detail_page == 0 ? y : D_TOP, yy = top0, r = 0;
    for (; r <= nprow; r++) {
        int need;
        if (r == nprow) {   /* al final, los lugares y las cosas */
            if (!others[0]) break;
            char line[1700];
            snprintf(line, sizeof line, T("Lugares y otros nombres: %s"), others);
            SetFont(f_small, SOFT);
            need = TextRectHeight(W - 2 * M, line, 0) + 20;
            if (yy + need > bottom && yy > (pg == 0 ? top0 : D_TOP)) { if (pg == detail_page) break; pg++; yy = D_TOP; }
            if (pg == detail_page) DrawTextRect(M, yy, W - 2 * M, need, line, ALIGN_LEFT);
            r++;
            break;
        }
        need = person_row(r, yy, 0);
        if (need > bottom - D_TOP) need = bottom - D_TOP;
        if (yy + need > bottom && yy > (pg == 0 ? top0 : D_TOP)) { if (pg == detail_page) break; pg++; yy = D_TOP; }
        if (pg == detail_page) {
            person_row(r, yy, 1);
            if (p_n < 40) { p_idx[p_n] = r; p_y0[p_n] = yy; p_y1[p_n] = yy + need; p_n++; }
        }
        yy += need;
    }
    last_page_end = r > nprow || (r == nprow && !others[0]);
}

/* ---- Notas: las del Cuaderno con la etiqueta del libro, y los subrayados ---- */
typedef struct { char path[600], title[200]; long mtime; } BookNote;
static BookNote bnotes[60];
static int nbnotes, bn_y0[5], bn_y1[5], bn_n, bn_all_y = -1;
static char btag[64];

static int by_note_date(const void *a, const void *b) { long x = ((const BookNote *)a)->mtime, y = ((const BookNote *)b)->mtime; return x < y ? 1 : x > y ? -1 : 0; }

static void load_book_notes(void)
{
    pockit_tag(books[detail].title, btag, sizeof btag);
    nbnotes = 0;
    char dir[700];
    pockit_path(dir, sizeof dir, "Notas");
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)) && nbnotes < 60) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.' || l < 4 || strcmp(e->d_name + l - 3, ".md")) continue;
        BookNote *n = &bnotes[nbnotes];
        snprintf(n->path, sizeof n->path, "%s/%s", dir, e->d_name);
        FILE *f = fopen(n->path, "r");
        char buf[2048], tags[16][48];
        int match = 0;
        n->title[0] = 0;
        while (f && fgets(buf, sizeof buf, f)) {
            buf[strcspn(buf, "\r\n")] = 0;
            int h = 0;
            while (buf[h] == '#') h++;
            if (!n->title[0] && ((h && buf[h] == ' ') || (!h && buf[0]))) snprintf(n->title, sizeof n->title, "%s", buf + (h ? h + 1 : 0));
            int k = pockit_tags(buf, tags, 16);
            for (int i = 0; i < k; i++) if (pockit_tag_matches(tags[i], btag)) match = 1;
        }
        if (f) fclose(f);
        if (!match) continue;
        struct stat st;
        n->mtime = stat(n->path, &st) ? 0 : st.st_mtime;
        if (!n->title[0]) snprintf(n->title, sizeof n->title, T("Nota"));
        nbnotes++;
    }
    if (d) closedir(d);
    qsort(bnotes, nbnotes, sizeof *bnotes, by_note_date);
}

/* ---- explicaciones de subrayados guardadas por la 2.1 (se siguen enseñando) ---- */
static char expl_q[80][120], *expl_t[80];
static int nexpl = -1;

static void load_expl(void)
{
    for (int i = 0; i < nexpl; i++) free(expl_t[i]);
    nexpl = 0;
    char p[900], *buf = malloc(4096);
    mem_path(p, sizeof p, "explicaciones.tsv");
    FILE *f = fopen(p, "r");
    while (f && nexpl < 80 && fgets(buf, 4096, f)) {
        char *t = strchr(buf, '\t');
        if (!t) continue;
        *t = 0;
        t[1 + strcspn(t + 1, "\n")] = 0;
        snprintf(expl_q[nexpl], 120, "%s", buf);
        expl_t[nexpl++] = strdup(t + 1);
    }
    if (f) fclose(f);
    free(buf);
}

static const char *explanation(const char *quote)
{
    char k[24];
    snprintf(k, sizeof k, "%016llx", ep_hash(quote));
    for (int i = 0; i < nexpl; i++) if (!strcmp(expl_q[i], k)) return expl_t[i];
    return NULL;
}

static void draw_notas(int y)
{
    Book *b = &books[detail];
    int bottom = d_bottom(), first = y;
    bn_n = 0;
    bn_all_y = -1;
    if (detail_page == 0) {
        char line[200];
        SetFont(f_bold, BLACK);
        DrawString(M, y, T("En tu Cuaderno"));
        y += 56;
        if (!nbnotes) {
            snprintf(line, sizeof line, T("Etiqueta una nota con #%s y aparecerá aquí."), btag);
            y = hint(y, line);
        }
        for (int i = 0; i < nbnotes && i < 4; i++) {
            char ds[60];
            ago(bnotes[i].mtime, ds, sizeof ds);
            SetFont(f_body, BLACK);
            DrawTextRect(M, y, W - 2 * M - 160, 46, bnotes[i].title, ALIGN_LEFT | DOTS);
            SetFont(f_small, SOFT);
            DrawTextRect(W - M - 160, y + 4, 160, 40, ds, ALIGN_RIGHT);
            bn_y0[bn_n] = y; bn_y1[bn_n] = y + 64; bn_n++;
            y += 64;
        }
        if (nbnotes > 4) {
            snprintf(line, sizeof line, T("Ver las %d notas con #%s  ›"), nbnotes, btag);
            SetFont(f_small, BLACK);
            DrawString(M, y + 4, line);
            bn_all_y = y;
            y += 60;
        }
        y += 24;
        SetFont(f_bold, BLACK);
        DrawString(M, y, T("Subrayados"));
        y += 60;
        if (!b->marks) { hint(y, T("Lo que subrayes en este libro aparecerá aquí.")); last_page_end = 1; return; }
        first = y;
    }
    last_page_end = draw_mark_list(0, b->title, detail_page, first, D_TOP, bottom);
}

static void draw_detail(void)
{
    Book *b = &books[detail];
    ai_on = ai_load_cfg();
    if (!ml_extra) ml_extra = explanation;
    SetFont(f_head, BLACK);
    DrawString(M - 20, 42, T("‹ Libros"));
    /* el libro: portada, título, autor y cómo vas */
    cover(b, M, 110, 150, 225);
    int tx = M + 180, tw = W - M - tx;
    SetFont(f_htitle, BLACK);
    int th = TextRectHeight(tw, b->title, 0);
    if (th > 112) th = 112;
    DrawTextRect(tx, 108, tw, th, b->title, ALIGN_LEFT | DOTS);
    SetFont(f_body, SOFT);
    DrawTextRect(tx, 112 + th, tw, 44, b->author[0] ? b->author : " ", ALIGN_LEFT | DOTS);
    char l1[160], l2[160], d[80];
    if (b->done) {
        if (b->completed_ts) { fecha(b->completed_ts, d, sizeof d); snprintf(l1, sizeof l1, T("Terminado el %s"), d); } else snprintf(l1, sizeof l1, T("Terminado"));
    } else if (b->progress > 0) snprintf(l1, sizeof l1, T("%d %%  ·  página %d de %d"), (int)(b->progress * 100 + 0.5), b->page, b->pages);
    else snprintf(l1, sizeof l1, T("Sin empezar"));
    if (!shelf_loaded) load_shelf();
    int cloud = in_shelf(b->shelf);
    if (b->shelf && (cloud || !b->gone))   /* su archivo: dónde está, y qué hacer con él */
        snprintf(l2, sizeof l2, "%s", !b->gone && cloud ? T("En el lector y en Dropbox") : !b->gone ? T("Solo en el lector") : T("En Dropbox, sin descargar"));
    else if (b->gone) snprintf(l2, sizeof l2, T("Ya no está en el lector"));
    else if (b->opened) { ago(b->opened, d, sizeof d); snprintf(l2, sizeof l2, T("Leído por última vez %s"), d); }
    else l2[0] = 0;
    if (b->progress > 0) bar(tx, 262, tw, 12, b->done ? 1 : b->progress);
    SetFont(f_small, SOFT);
    DrawTextRect(tx, 284, tw, 36, l1, ALIGN_LEFT | DOTS);
    if (b->shelf && (cloud || !b->gone)) file_button(tx, 312, tw < 520 ? tw : 520, 46, l2);   /* se despliega: descargar, quitar, borrar */
    else if (l2[0]) DrawTextRect(tx, 320, tw, 36, l2, ALIGN_LEFT | DOTS);
    /* pestañas */
    int segw = (W - 2 * M) / D_COUNT;
    for (int i = 0; i < D_COUNT; i++) {
        int on = i == dtab, x = M + i * segw;
        if (on) FillArea(x, D_TABS_Y, segw - 8, 70, BLACK); else { DrawRect(x, D_TABS_Y, segw - 8, 70, SOFT); DrawRect(x + 1, D_TABS_Y + 1, segw - 10, 68, LINE); }
        SetFont(on ? f_tabb : f_tab, on ? WHITE : BLACK);
        DrawTextRect(x, D_TABS_Y, segw - 8, 70, T(DTABS[i]), ALIGN_CENTER | VALIGN_MIDDLE);
    }
    switch (dtab) {
    case D_DONDE: draw_donde(D_TOP); break;
    case D_PERSONAJES: draw_personajes(D_TOP); break;
    case D_NOTAS: draw_notas(D_TOP); break;
    }
    pager(detail_page, last_page_end ? detail_page + 1 : detail_page + 2);
}

static void detail_tap(int x, int y)
{
    Book *fb = &books[detail];
    if (fb->shelf && y >= 276 && y < D_TABS_Y - 4 && x >= M + 160 && (in_shelf(fb->shelf) || !fb->gone)) { file_options(fb->shelf, fb->title, x, y); return; }
    if (y >= D_TABS_Y && y < D_TABS_Y + 70) {
        int t = (x - M) / ((W - 2 * M) / D_COUNT);
        if (t >= 0 && t < D_COUNT && t != dtab) { dtab = t; detail_page = 0; draw(); }
        return;
    }
    if (dtab == D_PERSONAJES) {
        if (frag_y >= 0 && y >= frag_y && y < frag_y + 60 && p_open >= 0) {   /* pasar de fragmento */
            if (x < W / 2 && p_frag > 0) p_frag--; else if (x >= W / 2 && p_frag + 1 < p_nfrag) p_frag++; else return;
            draw();
            return;
        }
        for (int i = 0; i < p_n; i++)
            if (y >= p_y0[i] && y < p_y1[i]) {
                p_open = p_open == p_idx[i] ? -1 : p_idx[i];
                p_frag = p_nfrag = 0;   /* prepare_detail busca dónde sale */
                draw();
                return;
            }
    }
    if (dtab == D_NOTAS) {
        for (int i = 0; i < bn_n; i++) if (y >= bn_y0[i] && y < bn_y1[i]) { cuaderno_open_note(bnotes[i].path); return; }
        if (bn_all_y >= 0 && y >= bn_all_y && y < bn_all_y + 60) { cuaderno_open_tag(btag); return; }
    }
}

static void prepare_detail(void)
{
    if (detail < 0) return;
    ensure_book();   /* antes de pintar: los avisos de «Preparando…» no se quedan en la pantalla */
    if (dtab == D_PERSONAJES) {
        load_people();
        if (p_open >= 0 && p_open < nprow && !p_nfrag && prow[p_open].det >= 0 && eb_state == 0) p_nfrag = ep_mentions(&eb, people[prow[p_open].det].name, readpos, p_offs, 300);
    }
    if (dtab == D_NOTAS) { load_book_notes(); load_expl(); }
}

/* ---------- Catálogos OPDS (opds.c): explorar, buscar y bajar libros ----------
 * Se entra desde Libros («Catálogos», solo si la web dejó alguno). Cada nivel que se abre se guarda
 * entero, con sus páginas ya leídas, para volver atrás sin esperar. */
#define MAX_CATS 12
#define CAT_DEPTH 10
#define CAT_TOP 250
static OpdsCatalog cats[MAX_CATS];
static int ncats = -1;
static int cat_args = -1, cat_arg[2];
static int cat_on;                 /* 0 no; 1 la lista de tus catálogos; 2 dentro de uno */
static int cat_i, cdepth, csheet = -1, cpill_x, cpill_w, cats_page;
static OpdsFeed sfeed[CAT_DEPTH];
static int spage[CAT_DEPTH];
static char stitle[CAT_DEPTH][300];
static char ckbd[200];
#define CF (sfeed[cdepth - 1])

static int cats_load(void) { if (ncats < 0) ncats = opds_catalogs(cats, MAX_CATS); return ncats; }
static int cat_has_pub(void)
{
    if (cat_on != 2) return 0;
    for (int i = 0; i < CF.n; i++) if (CF.e[i].pub) return 1;
    return 0;
}
static int cat_row_h(void) { return cat_has_pub() ? BOOK_ROW : 130; }
static int cat_rows(void) { int r = (H - PAGER_H - CAT_TOP) / cat_row_h(); return r < 1 ? 1 : r; }

static void cat_close_all(void) { while (cdepth) opds_free(&sfeed[--cdepth]); }

/* Abre una dirección del catálogo como un nivel más */
static int cat_push(const char *url, const char *title)
{
    if (!opds_online(1)) { draw(); Message(ICON_WARNING, T("Catálogos"), T("No hay conexión. Activa la wifi y vuelve a intentarlo."), 4000); return 0; }
    busy(T("Abriendo el catálogo…"));
    OpdsFeed f = { 0 };
    char err[300];
    if (!opds_fetch(&cats[cat_i], url, &f, err, sizeof err)) { opds_free(&f); draw(); Message(ICON_WARNING, cats[cat_i].name, err, 5000); return 0; }
    if (cdepth == CAT_DEPTH) opds_free(&sfeed[--cdepth]);
    sfeed[cdepth] = f;
    spage[cdepth] = 0;
    snprintf(stitle[cdepth], sizeof stitle[0], "%s", title && title[0] ? title : f.title[0] ? f.title : cats[cat_i].name);
    cdepth++;
    cat_on = 2;
    csheet = -1;
    return 1;
}

static void cat_open(int i)
{
    cat_close_all();
    cat_i = i;
    cat_push(cats[i].url, cats[i].name);
    if (!cdepth) cat_on = ncats > 1 ? 1 : 0;
}

static void cat_start(void)
{
    static int tidied;
    if (!tidied++) opds_tidy();   /* las portadas guardadas, que no crezcan sin fin */
    cats_load();
    if (ncats == 1) cat_open(0);
    else if (ncats > 1) { cat_on = 1; cats_page = 0; }
}

static void cat_back(void)
{
    if (csheet >= 0) csheet = -1;
    else if (cdepth > 1) opds_free(&sfeed[--cdepth]);
    else { cat_close_all(); cat_on = cat_on == 2 && ncats > 1 ? 1 : 0; }
    draw();
}

static void cat_back_label(char *out, size_t n)
{
    if (csheet >= 0) snprintf(out, n, "‹ %s", stitle[cdepth - 1]);
    else if (cat_on == 2 && cdepth > 1) snprintf(out, n, "‹ %s", stitle[cdepth - 2]);
    else if (cat_on == 2 && ncats > 1) snprintf(out, n, "%s", T("‹ Catálogos"));
    else snprintf(out, n, "%s", T("‹ Libros"));
}

/* Portada desde un archivo PNG o JPEG, escalada dentro de w×h */
static int img_cover(const char *path, const char *title, int x, int y, int w, int h)
{
    Book tmp = { 0 };
    tmp.title = (char *)(title && title[0] ? title : "?");
    tmp.cover = (char *)(path ? path : "");
    cover(&tmp, x, y, w, h);
    return 1;
}

static void cat_pager(int page, int pages, int more)
{
    if (pages <= 1 && !more) return;   /* more: el servidor tiene más páginas; el total no se sabe */
    int y = H - PAGER_H;
    DrawLine(M, y, W - M, y, LINE);
    char mid[40];
    if (more) snprintf(mid, sizeof mid, T("Página %d"), page + 1); else snprintf(mid, sizeof mid, T("%d de %d"), page + 1, pages);
    SetFont(f_small, SOFT);
    DrawTextRect(0, y, W, PAGER_H, mid, ALIGN_CENTER | VALIGN_MIDDLE);
    SetFont(f_head, page > 0 ? BLACK : LINE);
    DrawTextRect(M, y, W / 3, PAGER_H, T("‹ Anterior"), ALIGN_LEFT | VALIGN_MIDDLE);
    SetFont(f_head, page + 1 < pages || more ? BLACK : LINE);
    DrawTextRect(W - M - W / 3, y, W / 3, PAGER_H, T("Siguiente ›"), ALIGN_RIGHT | VALIGN_MIDDLE);
}

static void chevron(int y, int h)
{
    SetFont(f_head, SOFT);
    DrawTextRect(W - M - 40, y, 40, h, "›", ALIGN_RIGHT | VALIGN_MIDDLE);
}

static void cat_draw_list(void)
{
    char back[300];
    cat_back_label(back, sizeof back);
    SetFont(f_head, BLACK);
    DrawString(M - 20, 42, back);
    SetFont(f_title, BLACK);
    DrawString(M, 110, T("Catálogos"));
    SetFont(f_small, SOFT);
    DrawTextRect(M, 186, W - 2 * M, 40, T("Tus bibliotecas en línea. Se ponen desde la web."), ALIGN_LEFT | DOTS);
    int per = (H - PAGER_H - CAT_TOP) / 130, from = cats_page * per, y = CAT_TOP;
    for (int i = from; i < ncats && i < from + per; i++, y += 130) {
        char host[300];
        const char *h = strstr(cats[i].url, "://");
        snprintf(host, sizeof host, "%s", h ? h + 3 : cats[i].url);
        host[strcspn(host, "/?")] = 0;
        SetFont(f_bold, BLACK);
        DrawTextRect(M, y + 14, W - 2 * M - 60, 50, cats[i].name, ALIGN_LEFT | DOTS);
        SetFont(f_small, SOFT);
        DrawTextRect(M, y + 64, W - 2 * M - 60, 40, host, ALIGN_LEFT | DOTS);
        chevron(y, 120);
        DrawLine(M, y + 124, W - M, y + 124, LINE);
    }
    int pages = (ncats + per - 1) / per;
    cat_pager(cats_page, pages, 0);
}

static const char *cat_search_label(void) { return T("Buscar"); }
static int cat_can_search(void) { return cat_on == 2 && (CF.search[0] || cats[cat_i].search[0]); }

static void cat_draw_feed(void)
{
    char back[300];
    cat_back_label(back, sizeof back);
    SetFont(f_head, BLACK);
    DrawString(M - 20, 42, back);
    cpill_w = 0;
    int tw = W - 2 * M;
    if (cat_can_search()) {
        SetFont(f_small, BLACK);
        cpill_w = StringWidth(cat_search_label()) + 48;
        if (cpill_w < 170) cpill_w = 170;
        cpill_x = W - M - cpill_w;
        pill(cpill_x, 104, cpill_w, 62, cat_search_label(), 0);
        tw -= cpill_w + 24;
    }
    SetFont(f_htitle, BLACK);
    DrawTextRect(M, 108, tw, 64, stitle[cdepth - 1], ALIGN_LEFT | VALIGN_MIDDLE | DOTS);
    OpdsFeed *f = &CF;
    SetFont(f_small, SOFT);
    DrawTextRect(M, 186, W - 2 * M, 40, cdepth > 1 ? cats[cat_i].name : cat_has_pub() ? T("Toca un libro para verlo y bajarlo.") : T("Elige por dónde empezar."), ALIGN_LEFT | DOTS);
    int per = cat_rows(), rh = cat_row_h(), from = spage[cdepth - 1] * per, y = CAT_TOP, pubs = cat_has_pub();
    if (!f->n) { SetFont(f_body, SOFT); DrawTextRect(M, y + 20, W - 2 * M, 200, T("Aquí no hay nada todavía."), ALIGN_LEFT); }
    for (int i = from; i < f->n && i < from + per; i++, y += rh) {
        OpdsEntry *e = &f->e[i];
        if (pubs) {
            int tx = M + 140, tw2 = W - M - tx;
            if (e->pub || e->download[0]) {
                char cp[400] = "";   /* si ya está guardada, al momento; si no, después (cat_fill_covers) */
                if (!e->cover[0] || !opds_cover_local(e->cover, cp, sizeof cp)) cp[0] = 0;
                img_cover(cp, e->title, M, y, 110, 165);
            } else tx = M, tw2 = W - 2 * M - 60;
            SetFont(f_bold, BLACK);
            DrawTextRect(tx, y, tw2, 50, e->title, ALIGN_LEFT | DOTS);
            SetFont(f_small, SOFT);
            DrawTextRect(tx, y + 50, tw2, 40, e->author[0] ? e->author : " ", ALIGN_LEFT | DOTS);
            if (e->summary[0] && strcmp(e->summary, e->author)) DrawTextRect(tx, y + 96, tw2, 70, e->summary, ALIGN_LEFT | DOTS);
            if (!e->pub && !e->download[0]) chevron(y, 165);
            DrawLine(M, y + rh - 18, W - M, y + rh - 18, LINE);
        } else {
            SetFont(f_bold, BLACK);
            DrawTextRect(M, y + 14, W - 2 * M - 60, 50, e->title, ALIGN_LEFT | DOTS);
            SetFont(f_small, SOFT);
            DrawTextRect(M, y + 64, W - 2 * M - 60, 40, e->summary[0] ? e->summary : " ", ALIGN_LEFT | DOTS);
            chevron(y, 120);
            DrawLine(M, y + 124, W - M, y + 124, LINE);
        }
    }
    int pages = (f->n + per - 1) / per;
    cat_pager(spage[cdepth - 1], pages ? pages : 1, f->next[0] != 0);
}

/* Tras pintar: las portadas de la página, una a una (y los libros que solo traen su página, se leen) */
static void cat_fill_covers(void)
{
    if (cat_on != 2 || csheet >= 0 || !cat_has_pub()) return;
    OpdsFeed *f = &CF;
    int per = cat_rows(), rh = cat_row_h(), from = spage[cdepth - 1] * per, y = CAT_TOP;
    for (int i = from; i < f->n && i < from + per; i++, y += rh) {
        OpdsEntry *e = &f->e[i];
        if (!e->pub && !e->download[0]) continue;
        char path[400];
        int painted = e->cover[0] && opds_cover_local(e->cover, path, sizeof path);   /* ya salió al pintar */
        if (!e->resolved && !e->download[0]) {
            opds_resolve_entry(&cats[cat_i], e);
            if (e->author[0]) {   /* el autor, si venía en su página */
                FillArea(M + 140, y + 50, W - 2 * M - 140, 40, WHITE);
                SetFont(f_small, SOFT);
                DrawTextRect(M + 140, y + 50, W - 2 * M - 140, 40, e->author, ALIGN_LEFT | DOTS);
                PartialUpdate(M + 140, y + 50, W - 2 * M - 140, 40);
            }
        }
        e->resolved = 1;
        if (!painted && e->cover[0] && opds_cover(&cats[cat_i], e->cover, path, sizeof path)) {
            FillArea(M, y, 110, 165, WHITE);
            img_cover(path, e->title, M, y, 110, 165);
            PartialUpdate(M, y, 110, 165);
        }
    }
}

/* ---- la ficha de un libro del catálogo ---- */
static void size_text(long b, char *out, size_t n)
{
    if (b <= 0) out[0] = 0;
    else if (b < 1024 * 1024) snprintf(out, n, "%ld KB", (b + 1023) / 1024);
    else snprintf(out, n, "%.1f MB", b / 1048576.0);
}

static int sheet_btn_y(void) { return 120 + 450 - 96; }

static void cat_draw_sheet(void)
{
    OpdsEntry *e = &CF.e[csheet];
    char back[300];
    cat_back_label(back, sizeof back);
    SetFont(f_head, BLACK);
    DrawString(M - 20, 42, back);
    char path[400] = "";
    if (!(e->cover[0] && opds_cover(&cats[cat_i], e->cover, path, sizeof path))) path[0] = 0;
    img_cover(path, e->title, M, 120, 300, 450);
    int tx = M + 340, tw = W - M - tx;
    SetFont(f_htitle, BLACK);
    int th = TextRectHeight(tw, e->title, 0);
    if (th > 168) th = 168;
    DrawTextRect(tx, 116, tw, th, e->title, ALIGN_LEFT | DOTS);
    SetFont(f_body, SOFT);
    DrawTextRect(tx, 124 + th, tw, 88, e->author[0] ? e->author : " ", ALIGN_LEFT | DOTS);
    char kind[80], sz[24], info[120];
    size_text(e->length, sz, sizeof sz);
    char where[1300];
    int have = e->download[0] && opds_path(&cats[cat_i], e, where, sizeof where);
    const char *ext = strrchr(where, '.');
    snprintf(kind, sizeof kind, "%s", ext && e->download[0] ? ext + 1 : "");
    for (char *k = kind; *k; k++) *k = toupper((unsigned char)*k);
    if (!strcmp(kind, "EPUB")) snprintf(kind, sizeof kind, "ePub");
    snprintf(info, sizeof info, "%s%s%s", kind, kind[0] && sz[0] ? "  ·  " : "", sz);
    SetFont(f_small, SOFT);
    DrawTextRect(tx, sheet_btn_y() - 56, tw, 40, info[0] ? info : " ", ALIGN_LEFT | DOTS);
    int by = sheet_btn_y(), bh = 96;
    if (!e->download[0]) {
        DrawRect(tx, by, tw, bh, LINE);
        SetFont(f_body, SOFT);
        DrawTextRect(tx, by, tw, bh, T("No se puede bajar"), ALIGN_CENTER | VALIGN_MIDDLE);
    } else if (have) {
        FillArea(tx, by, tw, bh, BLACK);
        SetFont(f_bold, WHITE);
        DrawTextRect(tx, by, tw, bh, T("Leer ahora"), ALIGN_CENTER | VALIGN_MIDDLE);
        SetFont(f_small, SOFT);
        DrawTextRect(tx, by + bh + 10, tw, 40, T("Ya está en tu biblioteca"), ALIGN_LEFT | DOTS);
    } else {
        FillArea(tx, by, tw, bh, BLACK);
        SetFont(f_bold, WHITE);
        DrawTextRect(tx, by, tw, bh, T("Descargar"), ALIGN_CENTER | VALIGN_MIDDLE);
    }
    if (e->summary[0] && strcmp(e->summary, e->author)) {
        SetFont(f_body, BLACK);
        DrawTextRect(M, 640, W - 2 * M, H - 640 - 50, e->summary, ALIGN_LEFT | DOTS);
    }
}

static void cat_sheet_tap(int x, int y)
{
    OpdsEntry *e = &CF.e[csheet];
    int tx = M + 340, by = sheet_btn_y();
    if (x < tx || y < by || y > by + 96 || !e->download[0]) return;
    char path[1300], err[300], msg[400];
    if (opds_path(&cats[cat_i], e, path, sizeof path)) {
#ifndef EMULATOR
        OpenBook(path, "", 0);
#endif
        return;
    }
    if (!opds_online(1)) { Message(ICON_WARNING, cats[cat_i].name, T("No hay conexión. Activa la wifi y vuelve a intentarlo."), 4000); return; }
    snprintf(msg, sizeof msg, T("Bajando «%s»…"), e->title);
    busy(msg);
    if (!opds_download(&cats[cat_i], e, path, sizeof path, err, sizeof err)) { draw(); Message(ICON_WARNING, cats[cat_i].name, err, 5000); return; }
    int scanned = pockit_books_index(busy);   /* a la biblioteca del lector */
    pockit_shelf_report();
    reload_all();
    draw();
    if (scanned) FullUpdate();
}

static void cat_on_search(char *text)
{
    if (!text || !text[0]) { draw(); return; }
    char url[1300];
    if (!opds_search_url(&cats[cat_i], &CF, text, url, sizeof url)) { draw(); Message(ICON_WARNING, cats[cat_i].name, T("Este catálogo no deja buscar."), 4000); return; }
    char title[260];
    snprintf(title, sizeof title, "«%s»", text);
    cat_push(url, title);
    draw();
}

static void cat_open_entry(int i)
{
    OpdsEntry *e = &CF.e[i];
    if (e->pub || e->download[0]) {
        if (!e->download[0] && !e->resolved) { busy(T("Abriendo el libro…")); opds_resolve_entry(&cats[cat_i], e); }
        csheet = i;
    } else if (e->nav[0]) cat_push(e->nav, e->title);
    draw();
}

static void cat_page(int dir)
{
    if (cat_on == 1) {
        int per = (H - PAGER_H - CAT_TOP) / 130, pages = (ncats + per - 1) / per;
        if (dir > 0 && cats_page + 1 < pages) cats_page++; else if (dir < 0 && cats_page > 0) cats_page--; else return;
        draw();
        return;
    }
    if (csheet >= 0) return;
    int per = cat_rows(), *pg = &spage[cdepth - 1];
    if (dir < 0) { if (*pg > 0) { (*pg)--; draw(); } return; }
    if ((*pg + 2) * per > CF.n && CF.next[0]) {   /* la siguiente página del servidor, antes de que haga falta */
        char next[1300], err[300];
        snprintf(next, sizeof next, "%s", CF.next);
        if ((*pg + 1) * per >= CF.n) busy(T("Cargando…"));
        if (opds_online(1) && !opds_fetch(&cats[cat_i], next, &CF, err, sizeof err)) { CF.next[0] = 0; Message(ICON_WARNING, cats[cat_i].name, err, 4000); }
    }
    if ((*pg + 1) * per < CF.n) (*pg)++;
    draw();
}

static void cat_tap(int x, int y)
{
    if (y < 100 && x < W / 2) { cat_back(); return; }
    if (y > H - PAGER_H) { cat_page(x > W / 2 ? 1 : -1); return; }
    if (cat_on == 1) {
        int per = (H - PAGER_H - CAT_TOP) / 130, k = (y - CAT_TOP) / 130, i = cats_page * per + k;
        if (y >= CAT_TOP && k < per && i < ncats) { cat_open(i); draw(); }
        return;
    }
    if (csheet >= 0) { cat_sheet_tap(x, y); return; }
    if (cpill_w && y >= 94 && y < 180 && x >= cpill_x) {
        ckbd[0] = 0;
        OpenKeyboard(T("Buscar en el catálogo"), ckbd, sizeof ckbd - 1, KBD_NORMAL | KBD_NOEVTSHOW, cat_on_search);
        return;
    }
    int per = cat_rows(), k = (y - CAT_TOP) / cat_row_h(), i = spage[cdepth - 1] * per + k;
    if (y >= CAT_TOP && k < per && i < CF.n) cat_open_entry(i);
}

static void cat_draw(void)
{
    if (cat_on == 1) cat_draw_list();
    else if (csheet >= 0) cat_draw_sheet();
    else cat_draw_feed();
}

static void draw(void)
{
    prepare_detail();
    ClearScreen();
    if (cat_on) { cat_draw(); refresh(); cat_fill_covers(); return; }
    if (error_msg[0]) {
        header(T("Tu lectura"), NULL);
        SetFont(f_body, BLACK);
        DrawTextRect(M, 300, W - 2 * M, 300, error_msg, ALIGN_LEFT);
    } else if (detail >= 0) draw_detail();
    else switch (tab) {
        case RESUMEN: draw_resumen(); last_page_end = 1; break;
        case ACTIVIDAD: draw_actividad(); last_page_end = 1; break;
        case LIBROS: draw_libros(); break;
        case SUBRAYADOS: draw_subrayados(); break;
        case PALABRAS: draw_palabras(); break;
        default: break;
    }
    if (detail < 0) draw_tabs();
    refresh();
}

static void page(int dir)
{
    if (cat_on) { cat_page(dir); return; }
    int *pg = detail >= 0 ? &detail_page : &page_of[tab];
    if (detail < 0 && tab == ACTIVIDAD) {
        cal_month += dir; cal_day = 0;
        if (cal_month < 0) { cal_month = 11; cal_year--; }
        if (cal_month > 11) { cal_month = 0; cal_year++; }
    } else if (detail < 0 && tab == PALABRAS && vcards) {
        if (dir > 0 && card + 1 < nvocab) card++; else if (dir < 0 && card > 0) card--; else return;
        card_back = 0;
    } else if (dir > 0 && !last_page_end) (*pg)++;
    else if (dir < 0 && *pg > 0) (*pg)--;
    else return;
    draw();
}

static void open_detail(int i) { detail = i; detail_page = 0; dtab = D_DONDE; draw(); }

static void tap(int x, int y)
{
    if (cat_on) { cat_tap(x, y); return; }
    if (detail >= 0) {   /* la ficha: «‹ Libros», pestañas, páginas */
        if (y < 100 && x < W / 3) { detail = -1; draw(); return; }
        if (y > pager_y()) { page(x > W / 2 ? 1 : -1); return; }
        detail_tap(x, y);
        return;
    }
    if (y > H - TABS_H) {
        int t = x * NTABS / W;
        if (t != (int)tab) { tab = t; draw(); }
        return;
    }
    if (!(tab == PALABRAS && vcards) && pockit_back_hit(x, y)) { CloseApp(); return; }
    if ((tab == LIBROS || tab == SUBRAYADOS) && y > pager_y()) { page(x > W / 2 ? 1 : -1); return; }
    switch (tab) {
    case RESUMEN:
        for (int i = 0; i < nreading; i++) {
            int yy = reading_y0 + i * 210;
            if (y >= yy && y < yy + 200) { open_detail(reading_idx[i]); return; }
        }
        break;
    case ACTIVIDAD: {
        if (y >= TOP - 10 && y < TOP + 60) { page(x > W / 2 ? 1 : -1); return; }
        int cw = (W - 2 * M) / 7, ch = cal_cell_h(), y0 = cal_top();
        if (y < y0 || y >= y0 + 6 * ch || x < M) return;
        struct tm first = { 0 };
        first.tm_year = cal_year - 1900; first.tm_mon = cal_month; first.tm_mday = 1; first.tm_hour = 12; first.tm_isdst = -1;
        time_t f = mktime(&first);
        localtime_r(&f, &first);
        int k = ((y - y0) / ch) * 7 + (x - M) / cw, d = k - (first.tm_wday + 6) % 7 + 1;
        if (d >= 1 && d <= 31) { cal_day = d == cal_day ? 0 : d; draw(); }
        break;
    }
    case LIBROS: {
        if (y >= TOP - 8 && y < LIB_TOP) {   /* filtros */
            for (int i = 0; i < LF_COUNT; i++)
                if (x >= lchip_x[i] && x < lchip_x[i] + lchip_w[i]) { lfilter = i; page_of[LIBROS] = 0; draw(); return; }
            break;
        }
        if (y >= 94 && y < 180) {   /* buscar */
            if (lcat_w && x >= lcat_x && x < lcat_x + lcat_w) { cat_start(); draw(); break; }
            if (x >= lchip_x[LF_COUNT]) {
                if (lquery[0]) { lquery[0] = 0; page_of[LIBROS] = 0; draw(); }
                else { lquery_kbd[0] = 0; OpenKeyboard(T("Buscar un libro"), lquery_kbd, sizeof lquery_kbd - 1, KBD_NORMAL | KBD_NOEVTSHOW, on_search); }
            }
            break;
        }
        int k = (y - LIB_TOP) / BOOK_ROW, r = page_of[LIBROS] * libros_rows() + k;
        build_lib_rows();
        if (y < LIB_TOP || k >= libros_rows() || r >= nlrows) break;
        if (lrows[r] < 0) {
            char title[300];
            NubeBook *nb = &shelf[cloud_rows[-lrows[r] - 1]];
            pretty_name(nb->name, title, sizeof title);
            file_options(nb->name, title, x, y);
        } else open_detail(lrows[r]);
        break;
    }
    case PALABRAS:
        palabras_tap(x, y);
        draw();
        break;
    default: break;
    }
}

static int handler(int type, int par1, int par2)
{
    switch (type) {
    case EVT_INIT: {
        SetPanelType(PANEL_DISABLED);   /* sin barra de estado: si no, el primer pintado sale desplazado */
        W = ScreenWidth(); H = ScreenHeight();
        f_title = OpenFont(DEFAULTFONTB, 60, 1);
        f_big = OpenFont(DEFAULTFONTB, 58, 1);
        f_huge = OpenFont(DEFAULTFONTB, 84, 1);
        f_head = OpenFont(DEFAULTFONT, 38, 1);
        f_htitle = OpenFont(DEFAULTFONTB, 44, 1);
        f_body = OpenFont(DEFAULTFONT, 34, 1);
        f_bold = OpenFont(DEFAULTFONTB, 36, 1);
        f_ital = OpenFont(DEFAULTFONTI, 34, 1);
        f_small = OpenFont(DEFAULTFONT, 28, 1);
        f_smallb = OpenFont(DEFAULTFONTB, 28, 1);
        f_tab = OpenFont(DEFAULTFONT, 30, 1);
        f_tabb = OpenFont(DEFAULTFONTB, 30, 1);
        f_tiny = OpenFont(DEFAULTFONT, 24, 1);
        load_data();
        if (!nevents) { load_vocab(); build_events(); }
        time_t now = time(NULL);
        struct tm tn;
        localtime_r(&now, &tn);
        cal_year = tn.tm_year + 1900; cal_month = tn.tm_mon;
        break;
    }
    case EVT_SHOW:
        if (cat_args >= 0) {   /* emulador: abrir los catálogos y las entradas pedidas */
            int n = cat_args;
            cat_args = -1;
            cat_start();
            for (int i = 0; i < n && i < 2; i++) {
                if (cat_on == 1 && cat_arg[i] < ncats) cat_open(cat_arg[i]);
                else if (cat_on == 2 && cat_arg[i] < CF.n) { cat_open_entry(cat_arg[i]); if (csheet >= 0) break; }
            }
        }
        draw();
        break;
    case EVT_POINTERUP:
        tap(par1, par2);
        return 1;
    case EVT_KEYPRESS:
        if (par1 == IV_KEY_BACK || par1 == IV_KEY_HOME || par1 == IV_KEY_MENU) {
            if (cat_on) cat_back();
            else if (detail >= 0) { detail = -1; draw(); } else CloseApp();
            return 1;
        }
        if (par1 == IV_KEY_NEXT || par1 == IV_KEY_NEXT2 || par1 == IV_KEY_DOWN || par1 == IV_KEY_RIGHT) { page(1); return 1; }
        if (par1 == IV_KEY_PREV || par1 == IV_KEY_PREV2 || par1 == IV_KEY_UP || par1 == IV_KEY_LEFT) { page(-1); return 1; }
        break;
    }
    return 0;
}

/* ---------- que la biblioteca del lector vea los libros que baja Pockit ----------
 * La sincronización deja los libros en Pockit/Biblioteca, pero la biblioteca del lector solo busca
 * libros nuevos al encenderse o al desconectar el cable. BookReady() le avisa de cada uno (en el
 * firmware 6.11 basta; en el 6.10 del Verse, no). Si a los pocos segundos sigue sin tenerlos, Pockit
 * pasa el buscador de libros del propio lector (scanner.app), como hace él al desconectar el cable,
 * y lo para en cuanto dice «Scan finished» (si no, se queda abierto).
 * Lo que pasa queda en system/config/pockit/biblioteca.log, para ver por cable qué falló. */
#define BIBLIOTECA FLASHDIR "/Pockit/Biblioteca"
#define BIB_LOG FLASHDIR "/system/config/pockit/biblioteca.log"
#define MAX_TOLD 64
static char told[MAX_TOLD][300];
static int ntold;

static void bib_log(const char *fmt, const char *a, int n)
{
    struct stat sb;
    if (!stat(BIB_LOG, &sb) && sb.st_size > 40000) remove(BIB_LOG);   /* que no crezca */
    FILE *f = fopen(BIB_LOG, "a");
    if (!f) return;
    char when[32];
    time_t t = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
    fprintf(f, "%s  ", when);
    fprintf(f, fmt, a ? a : "", n);
    fprintf(f, "\n");
    fclose(f);
}

static int in_library(sqlite3 *lib, const char *folder, const char *fn)
{
    sqlite3_stmt *st;
    if (db_prepare(lib, "select 1 from files f join folders fo on fo.id = f.folder_id where fo.name = ? and f.filename = ?", -1, &st, NULL)) return 1;
    db_bind_text(st, 1, folder, -1, NULL);
    db_bind_text(st, 2, fn, -1, NULL);
    int found = db_step(st) == SQLITE_ROW;
    db_finalize(st);
    return found;
}

/* cuenta los que faltan; con notify avisa de los nuevos (y los cuenta en *fresh) */
static int missing_in(sqlite3 *lib, const char *dir, const char *dbdir, int notify, int *fresh, int depth)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[1024], dbpath[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        snprintf(dbpath, sizeof dbpath, "%s/%s", dbdir, e->d_name);
        struct stat sb;
        if (stat(path, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { if (depth < 4) n += missing_in(lib, path, dbpath, notify, fresh, depth + 1); continue; }
        if (!is_book(e->d_name) || in_library(lib, dbdir, e->d_name)) continue;
        n++;
        if (!notify) continue;
        int i = 0;
        while (i < ntold && strcmp(told[i], dbpath)) i++;
        if (i < ntold) continue;   /* ya avisado en esta sesión */
        if (ntold < MAX_TOLD) snprintf(told[ntold++], sizeof told[0], "%s", dbpath);
        if (fresh) (*fresh)++;
        bib_log("falta en la biblioteca: %s", dbpath, 0);
#ifndef EMULATOR
        BookReady(path);
#endif
    }
    closedir(d);
    return n;
}

static int books_missing(int notify, int *fresh)
{
    struct stat sb;
    if (stat(BIBLIOTECA, &sb) || !load_sqlite()) return 0;
    sqlite3 *lib = NULL;
    if (db_open(EXPLORER, &lib, SQLITE_OPEN_READONLY, NULL)) { if (lib) db_close(lib); return 0; }
    int n = missing_in(lib, BIBLIOTECA, "/mnt/ext1/Pockit/Biblioteca", notify, fresh, 0);
    db_close(lib);
    return n;
}
int pockit_books_missing(int notify) { return books_missing(notify, NULL); }

/* El buscador del lector, esperando a que acabe (como mucho 90 s). wait=0: aparte, sin esperar. */
static void run_scanner(int wait)
{
#ifndef EMULATOR
    const char *fw = GetSoftwareVersion();
    bib_log("firmware %s: se pasa el buscador del lector", fw ? fw : "?", 0);
    char cmd[1900], secs[300] = "";
    for (int i = 1; i <= 90; i++) snprintf(secs + strlen(secs), sizeof secs - strlen(secs), "%d ", i);   /* la shell del lector no sabe sumar */
    /* todo lo que diga la shell va al registro: si algo falla, se ve por qué */
    snprintf(cmd, sizeof cmd,
        "exec >>'" BIB_LOG "' 2>&1 </dev/null; "
        "S=/ebrmain/bin/scanner.app; [ -x $S ] || S=/ebrmain/cramfs/bin/scanner.app; "
        "[ -x $S ] || { echo '  no hay scanner.app'; exit 0; }; "
        "echo \"  buscador: $S\"; "
        "R=; %s"
        "$R sh -c '$0 </dev/null >/tmp/pk-scan.log 2>&1 & P=$!; r=tiempo; "
        "for i in %s; do sleep 1; grep -q \"Scan finished\" /tmp/pk-scan.log && { r=ok; break; }; "
        "kill -0 $P 2>/dev/null || { r=salio; break; }; done; kill $P 2>/dev/null; "
        "echo \"  buscador: $r en $i s; $(tail -c 300 /tmp/pk-scan.log | tr \"\\n\" \" \")\"' $S%s",
        wait ? "" : "command -v setsid >/dev/null 2>&1 && R=setsid; ", secs, wait ? "" : " &");
    int rc = system(cmd);
    bib_log("  system() = %s%d", "", rc);
#else
    (void)wait;
#endif
}

/* Tras sincronizar: avisa de los libros nuevos y, si el aviso no basta, pasa el buscador.
 * Devuelve 1 si se pasó el buscador (la pantalla hay que repintarla). */
int pockit_books_index(void (*progress)(const char *msg))
{
    int fresh = 0;
    int n = books_missing(1, &fresh);
    if (!n || !fresh) return 0;   /* nada nuevo (si ya se intentó, al cerrar Pockit otra vez) */
    for (int i = 0; i < 6 && n; i++) { usleep(500000); n = books_missing(0, NULL); }   /* a ver si con el aviso basta */
    bib_log("tras el aviso faltan %s%d", "", n);
    if (!n) return 0;
    if (progress) progress(T("Añadiendo a la biblioteca del lector…"));
    run_scanner(1);
#ifndef EMULATOR
    /* el buscador pinta su propia pantalla y deja la del lector descolocada (lo de abajo, arriba):
     * se vuelve a dejar la pantalla como la quiere Pockit antes de repintar */
    SetOrientation(GetOrientation());
    SetPanelType(PANEL_DISABLED);
    ClearScreen();
    FullUpdate();
#endif
    n = books_missing(0, NULL);
    bib_log("tras el buscador faltan %s%d", "", n);
    return 1;
}

/* Al cerrar Pockit: si aún falta alguno, el buscador otra vez, aparte (sigue aunque Pockit se cierre). */
void pockit_books_scan(void)
{
    if (!pockit_books_missing(0)) return;
    run_scanner(0);
}

void lectura_args(int argc, char *argv[])
{
    /* para las capturas del emulador: «lectura <pestaña> [libro [pestaña de la ficha [nombre abierto]]]» */
    if (argc > 1) tab = atoi(argv[1]);
    if (argc > 2 && tab == LIBROS && !strcmp(argv[2], "cat")) {   /* «lectura 2 cat [entrada [entrada]]»: los catálogos */
        cat_args = argc - 3;
        for (int i = 0; i < 2 && i < argc - 3; i++) cat_arg[i] = atoi(argv[3 + i]);
        return;
    }
    if (argc > 2 && tab == LIBROS) detail = atoi(argv[2]);
    if (argc > 3 && tab == LIBROS) dtab = atoi(argv[3]);
    if (argc > 4 && tab == LIBROS) p_open = atoi(argv[4]), people_for = detail;
    if (argc > 2 && tab == PALABRAS) { vcards = 1; card_back = atoi(argv[2]); }
    if (argc > 2 && tab == ACTIVIDAD) cal_day = atoi(argv[2]);
}

int lectura_handler(int type, int par1, int par2) { return handler(type, par1, par2); }

/* ---------- lo que Lectura le da al Inicio ---------- */
static void ensure_data(void) { if (!data_loaded) { load_data(); load_vocab(); build_events(); } }

/* Tras descargar, quitar o borrar un libro: todo otra vez (la ficha abierta sigue en su libro) */
static void reload_all(void)
{
    char title[300] = "";
    if (detail >= 0) snprintf(title, sizeof title, "%s", books[detail].title);
    nbooks = nmarks = nwords = nevents = 0;
    memset(vstate, 0, sizeof vstate);
    memset(rstate, 0, sizeof rstate);
    data_loaded = shelf_loaded = 0;
    eb_for = -1;
    ensure_data();
    load_shelf();
    if (detail >= 0) { detail = -1; for (int i = 0; i < nbooks; i++) if (!strcmp(books[i].title, title)) detail = i; }
}

int lectura_now(PockitReading *out)
{
    ensure_data();
    memset(out, 0, sizeof *out);
    for (int i = 0; i < nbooks; i++) {
        Book *b = &books[i];
        if (b->done || b->gone || b->progress <= 0) continue;
        snprintf(out->title, sizeof out->title, "%s", b->title);
        snprintf(out->author, sizeof out->author, "%s", b->author);
        snprintf(out->cover, sizeof out->cover, "%s", b->cover);
        out->progress = b->progress; out->page = b->page; out->pages = b->pages; out->opened = b->opened;
        out->ok = 1;
        return 1;
    }
    return 0;
}

int lectura_week(int active[7])
{
    ensure_data();
    time_t now = time(NULL);
    struct tm tn;
    localtime_r(&now, &tn);
    int wd = (tn.tm_wday + 6) % 7;
    long today = day_start(now);
    for (int d = 0; d < 7; d++) active[d] = d <= wd && active_day(today + (d - wd) * 86400L);
    return wd;
}

void lectura_open_current(void)
{
    ensure_data();
    for (int i = 0; i < nbooks; i++)
        if (!books[i].done && !books[i].gone && books[i].progress > 0) { detail = i; detail_page = 0; dtab = D_DONDE; break; }
    pockit_open(MOD_LECTURA);
}

/* ---------- lo que Lectura le da a Pockit AI (solo lectura; apunta a la memoria de este módulo) ---------- */
int lectura_book(int i, PockitBook *out)
{
    ensure_data();
    if (i < 0 || i >= nbooks) return 0;
    Book *b = &books[i];
    *out = (PockitBook){ b->title, b->author, b->path, b->position, b->progress, b->done, b->page, b->pages,
                         b->marks, b->words, b->added, b->opened, b->completed_ts, b->gone };
    return 1;
}

int lectura_mark(int i, PockitMark *out)
{
    ensure_data();
    if (i < 0 || i >= nmarks) return 0;
    Mark *m = &marks[i];
    *out = (PockitMark){ m->text, m->note ? m->note : "", m->book, m->extra ? m->extra : "", m->ts, m->word, vstate[i] };
    return 1;
}
