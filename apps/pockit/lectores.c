/*
 * lectores.c: la página por la que vas, compartida con tus otros lectores (cualquiera
 * con CrossPoint o KOReader), con el protocolo abierto kosync.
 *
 *  - La cuenta (servidor, usuario y el MD5 de la contraseña, nunca la contraseña) la deja
 *    pockit.yous.dev al conectar el lector por cable, en system/config/pockit/lectores.cfg.
 *  - Cada libro se reconoce por el MD5 de su nombre de archivo, como hace CrossPoint por defecto
 *    (o del contenido, como KOReader, con metodo=contenido). Basta con que el ePub se llame igual.
 *  - Subir: los libros que el lector nativo ha movido desde la última vez. Su posición (un CFI
 *    en system/config/books.db) se traduce al XPointer de kosync (common/posicion.h).
 *  - Bajar: lo que otro lector ha movido después. Con crosspoint-sync se pide solo lo que ha
 *    cambiado (/api/v1/progress/changes); con un servidor kosync normal, libro a libro, los
 *    últimos que has abierto. Se escribe donde lo lee el lector: books.db (Tags) y
 *    explorer-3.db (books_settings), así que el libro se abre en esa página.
 *  - Gana el más reciente. Lo que trae no se vuelve a subir.
 *  - Subrayados: con crosspoint-sync, los tuyos (con su nota y su color) van a tu cuenta, donde los
 *    ven tus otros lectores y pockit.yous.dev. Los que borras aquí se borran allí. Lo que subrayas en
 *    otro lector se escribe en el PocketBook (ks_pull_marks). Una palabra suelta viaja como cualquier subrayado
 *    (sin la definición del diccionario); Pockit y la web solo la enseñan aparte, como vocabulario.
 */
#ifndef KOSYNC_TEST
#include "inkview.h"
#include "pockit.h"
#endif
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include "../../common/json.h"
#include "../../common/md5.h"
#include "../../common/posicion.h"

#ifdef KOSYNC_TEST
#define T(s) (s)
#endif

#define KS_DIR FLASHDIR "/system/config/pockit"
#define KS_CFG KS_DIR "/lectores.cfg"     /* server=, user=, key= (MD5 de la contraseña), metodo= */
#define KS_STATE KS_DIR "/lectores.tsv"   /* qué se subió y qué se trajo de cada libro */
#define KS_LAST KS_DIR "/lectores-ultima.txt"
#define KS_DAYS KS_DIR "/lectores-dias.txt"     /* días leídos en cualquiera de tus lectores, según el servidor */
#define KS_MARKS KS_DIR "/lectores-subrayados.tsv"   /* subrayados subidos: id, libro y MD5 de cómo estaban */
#define KS_PULLED KS_DIR "/lectores-traidos.tsv"    /* subrayados de otros lectores traídos aquí: id, libro, OID */
#define KS_BOOKSDB FLASHDIR "/system/config/books.db"
#define KS_EXPLORER FLASHDIR "/system/explorer-3/explorer-3.db"
#define KS_HDR "/tmp/pk-lectores-cabecera.txt"
#define KS_BODY "/tmp/pk-lectores-peticion.json"
#define KS_OUT "/tmp/pk-lectores-respuesta.json"
#define KS_DEVICE "PocketBook"
#define KS_RECENT 15   /* sin /changes: cuántos libros (los últimos abiertos) se preguntan uno a uno */

/* ---------- SQLite por dlopen (el lector trae libsqlite3; el SDK, no su cabecera) ---------- */
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
static struct {
    int (*open)(const char *, sqlite3 **, int, const char *);
    int (*prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
    int (*step)(sqlite3_stmt *);
    const unsigned char *(*text)(sqlite3_stmt *, int);
    long long (*integer)(sqlite3_stmt *, int);
    int (*bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
    int (*bind_int)(sqlite3_stmt *, int, long long);
    int (*finalize)(sqlite3_stmt *);
    int (*close)(sqlite3 *);
    int (*busy)(sqlite3 *, int);
    int (*changes)(sqlite3 *);
} sq;
#define SQ_ROW 100
#define SQ_DONE 101
#define SQ_RW 2

static int sq_load(void)
{
    if (sq.open) return 1;
    const char *names[] = { "libsqlite3.so.0", "libsqlite3.so", "libsqlite3.dylib", "/usr/lib/libsqlite3.dylib", NULL };
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW);
    if (!h) return 0;
    sq.open = dlsym(h, "sqlite3_open_v2");
    sq.prepare = dlsym(h, "sqlite3_prepare_v2");
    sq.step = dlsym(h, "sqlite3_step");
    sq.text = dlsym(h, "sqlite3_column_text");
    sq.integer = dlsym(h, "sqlite3_column_int64");
    sq.bind_text = dlsym(h, "sqlite3_bind_text");
    sq.bind_int = dlsym(h, "sqlite3_bind_int64");
    sq.finalize = dlsym(h, "sqlite3_finalize");
    sq.close = dlsym(h, "sqlite3_close");
    sq.busy = dlsym(h, "sqlite3_busy_timeout");
    sq.changes = dlsym(h, "sqlite3_changes");
    return sq.open && sq.prepare && sq.step && sq.text && sq.integer && sq.bind_text && sq.bind_int && sq.finalize && sq.close && sq.busy && sq.changes;
}

static sqlite3 *sq_db(const char *path)
{
    sqlite3 *db = NULL;
    if (sq.open(path, &db, SQ_RW, NULL)) { if (db) sq.close(db); return NULL; }
    sq.busy(db, 3000);   /* si el lector está escribiendo, se espera */
    return db;
}

static const char *sq_col(sqlite3_stmt *s, int i) { const unsigned char *t = sq.text(s, i); return t ? (const char *)t : ""; }

/* Ejecuta una sentencia con parámetros de texto ('s') o enteros ('i'). Devuelve las filas cambiadas, o -1. */
static int sq_run(sqlite3 *db, const char *sql, const char *types, ...)
{
    sqlite3_stmt *st;
    if (sq.prepare(db, sql, -1, &st, NULL)) return -1;
    va_list ap;
    va_start(ap, types);
    for (int i = 0; types[i]; i++) {
        if (types[i] == 's') sq.bind_text(st, i + 1, va_arg(ap, const char *), -1, (void (*)(void *))-1);
        else sq.bind_int(st, i + 1, va_arg(ap, long long));
    }
    va_end(ap);
    int r = sq.step(st);
    sq.finalize(st);
    return r == SQ_DONE || r == SQ_ROW ? sq.changes(db) : -1;
}

/* ---------- la cuenta ---------- */
typedef struct { char server[300], user[200], key[40], device_id[40]; int content_id; } KsCfg;

static int ks_cfg(KsCfg *c)
{
    memset(c, 0, sizeof *c);
    FILE *f = fopen(KS_CFG, "r");
    if (!f) return 0;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "server")) snprintf(c->server, sizeof c->server, "%s", v);
        else if (!strcmp(line, "user")) snprintf(c->user, sizeof c->user, "%s", v);
        else if (!strcmp(line, "key")) snprintf(c->key, sizeof c->key, "%s", v);
        else if (!strcmp(line, "metodo")) c->content_id = !strcmp(v, "contenido");
    }
    fclose(f);
    if (!c->server[0]) snprintf(c->server, sizeof c->server, "https://sync.crosspointreader.com");
    if (!strstr(c->server, "://")) { char t[300]; snprintf(t, sizeof t, "https://%s", c->server); snprintf(c->server, sizeof c->server, "%s", t); }
    size_t l = strlen(c->server);
    while (l && c->server[l - 1] == '/') c->server[--l] = 0;
    /* el mismo «device_id» siempre: el servidor guarda una fila por lector */
    char mac[64] = "", hex[33];
    FILE *m = fopen("/sys/class/net/wlan0/address", "r");
    if (m) { if (!fgets(mac, sizeof mac, m)) mac[0] = 0; fclose(m); }
    md5_str(mac[0] ? mac : "pockit", hex);
    snprintf(c->device_id, sizeof c->device_id, "pockit-%.12s", hex);
    return c->user[0] && strlen(c->key) == 32;
}

int lectores_configured(void) { KsCfg c; return ks_cfg(&c); }

void lectores_unlink(void) { remove(KS_CFG); remove(KS_STATE); remove(KS_LAST); remove(KS_DAYS); remove(KS_MARKS); remove(KS_PULLED); }

/* ---------- HTTP (curl, como Dropbox y la IA) ---------- */
/* Devuelve el código HTTP (respuesta en KS_OUT), o -<código de curl> si no llegó al servidor. */
static int ks_http(const KsCfg *c, const char *method, const char *path, const char *body)
{
    FILE *h = fopen(KS_HDR, "w");
    if (!h) return -1;
    fprintf(h, "x-auth-user: %s\nx-auth-key: %s\nAccept: application/vnd.koreader.v1+json\nContent-Type: application/json\n", c->user, c->key);
    fclose(h);
    if (body) { FILE *b = fopen(KS_BODY, "w"); if (!b) { remove(KS_HDR); return -1; } fputs(body, b); fclose(b); }
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "curl -s -L -m 30 -o '%s' -w '%%{http_code}' -H @" KS_HDR " -X %s %s '%s%s'",
             KS_OUT, method, body ? "--data-binary @" KS_BODY : "", c->server, path);
    FILE *p = popen(cmd, "r");
    if (!p) { remove(KS_HDR); return -1; }
    char code[16] = "";
    if (!fgets(code, sizeof code, p)) code[0] = 0;
    int st = pclose(p);
    remove(KS_HDR);   /* lleva la clave: no se deja en /tmp */
    if (body) remove(KS_BODY);
    int ex = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    return ex ? -ex : atoi(code);
}

static char *ks_slurp(long *len)
{
    FILE *f = fopen(KS_OUT, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc(n + 1);
    if (fread(s, 1, n, f) != (size_t)n) n = 0;
    s[n] = 0;
    fclose(f);
    remove(KS_OUT);
    if (len) *len = n;
    return s;
}

/* ---------- los libros del lector ---------- */
typedef struct {
    long oid;
    char doc[33], path[600], folder[400], name[300], title[300], authors[200], cfi[400];
    long ts;       /* cuándo movió el lector la posición (TimeEdt) */
    double pct;
    long pushed, applied;   /* del estado: hasta cuándo se subió y qué se trajo */
    char synced[33];        /* del estado: MD5 de la posición la última vez que se sincronizó */
    int moved;              /* la posición es otra desde entonces: has leído aquí */
} KsBook;

/* 1 en la app (con InkView): puede cerrar el libro si el lector lo tiene abierto. 0 en el proceso de fondo. */
int lectores_ui;

static KsBook *bk;
static int nbk;
static long ks_cursor, ks_since;   /* ks_since: cuándo se conectó la cuenta */
static int ks_stock;               /* el servidor es kosync normal, sin /api/v1 */

static int ks_books(sqlite3 *db, int content_id)
{
    const char *sql =
        "select b.OID, b.Title, b.Authors, p.Path, f.Name, t.Val, t.TimeEdt, "
        "(select Val from Tags where ItemID = b.OID and TagID = (select OID from TagNames where TagName = 'doc.read_progress')) "
        "from Books b join Files f on f.BookID = b.OID join Paths p on p.OID = f.PathID "
        "left join Tags t on t.ItemID = b.OID and t.TagID = (select OID from TagNames where TagName = 'doc.last_read_position') "
        "where lower(f.Name) like '%.epub' order by t.TimeEdt desc";
    sqlite3_stmt *st;
    if (sq.prepare(db, sql, -1, &st, NULL)) return -1;
    int cap = 0;
    nbk = 0;
    while (sq.step(st) == SQ_ROW) {
        if (nbk == cap) { cap = cap ? cap * 2 : 64; bk = realloc(bk, cap * sizeof *bk); }
        KsBook *b = &bk[nbk];
        memset(b, 0, sizeof *b);
        b->oid = sq.integer(st, 0);
        snprintf(b->title, sizeof b->title, "%s", sq_col(st, 1));
        snprintf(b->authors, sizeof b->authors, "%s", sq_col(st, 2));
        const char *dir = sq_col(st, 3);
        snprintf(b->name, sizeof b->name, "%s", sq_col(st, 4));
        snprintf(b->folder, sizeof b->folder, "%s", dir);
        size_t fl = strlen(b->folder);
        if (fl > 1 && b->folder[fl - 1] == '/') b->folder[fl - 1] = 0;
        /* books.db guarda /mnt/ext1/…; en el emulador y en las pruebas, la memoria está en FLASHDIR */
        if (!strncmp(dir, "/mnt/ext1/", 10)) snprintf(b->path, sizeof b->path, "%s/%s%s", FLASHDIR, dir + 10, b->name);
        else snprintf(b->path, sizeof b->path, "%s%s", dir, b->name);
        snprintf(b->cfi, sizeof b->cfi, "%s", sq_col(st, 5));
        b->ts = sq.integer(st, 6);
        b->pct = atof(sq_col(st, 7));
        if (content_id) { if (md5_koreader_file(b->path, b->doc)) continue; }
        else md5_str(b->name, b->doc);
        nbk++;
    }
    sq.finalize(st);
    return nbk;
}

static KsBook *ks_find(const char *doc)
{
    for (int i = 0; i < nbk; i++) if (!strcmp(bk[i].doc, doc)) return &bk[i];
    return NULL;
}

static void ks_load_state(void)
{
    ks_cursor = ks_since = 0;
    FILE *f = fopen(KS_STATE, "r");
    char line[200];
    while (f && fgets(line, sizeof line, f)) {
        char doc[64], h[40] = "";
        long a, b;
        if (sscanf(line, "cursor\t%ld", &a) == 1) { ks_cursor = a; continue; }
        if (sscanf(line, "desde\t%ld", &a) == 1) { ks_since = a; continue; }
        if (sscanf(line, "%63s\t%ld\t%ld\t%39s", doc, &a, &b, h) < 3) continue;
        for (int i = 0; i < nbk; i++) if (!strcmp(bk[i].doc, doc)) { bk[i].pushed = a; bk[i].applied = b; snprintf(bk[i].synced, sizeof bk[i].synced, "%s", h); }
    }
    if (f) fclose(f);
    /* el lector vuelve a guardar la misma página al cerrar el libro, aunque no hayas leído: eso no cuenta */
    for (int i = 0; i < nbk; i++) {
        char hex[33];
        md5_str(bk[i].cfi, hex);
        bk[i].moved = !bk[i].synced[0] || strcmp(hex, bk[i].synced);
    }
    if (!ks_since) ks_since = (long)time(NULL);
}

static void ks_save_state(void)
{
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.nuevo", KS_STATE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "cursor\t%ld\ndesde\t%ld\n", ks_cursor, ks_since);
    for (int i = 0; i < nbk; i++) if ((bk[i].pushed || bk[i].applied) && !(i && !strcmp(bk[i].doc, bk[i - 1].doc))) fprintf(f, "%s\t%ld\t%ld\t%s\n", bk[i].doc, bk[i].pushed, bk[i].applied, bk[i].synced[0] ? bk[i].synced : "-");
    fclose(f);
    rename(tmp, KS_STATE);
}

/* ---------- subir ---------- */
static int ks_push(const KsCfg *c, KsBook *b)
{
    char xp[600];
    if (po_cfi_to_xpath(b->path, b->cfi, xp, sizeof xp)) {
        /* sin poder leer el capítulo, al menos el capítulo */
        const char *s = strstr(b->cfi, "epubcfi(/6/");
        if (!s) return 0;
        snprintf(xp, sizeof xp, "/body/DocFragment[%d]/body", atoi(s + 11) / 2);
    }
    char pct[32];
    snprintf(pct, sizeof pct, "%.4f", b->pct < 0 ? 0 : b->pct > 1 ? 1 : b->pct);
    JBuf j = { 0 };
    jb_cat(&j, "{\"document\":"); jb_str(&j, b->doc);
    jb_cat(&j, ",\"progress\":"); jb_str(&j, xp);
    jb_cat(&j, ",\"percentage\":"); jb_cat(&j, pct);
    jb_cat(&j, ",\"device\":\"" KS_DEVICE "\",\"device_id\":"); jb_str(&j, c->device_id);
    jb_cat(&j, ",\"metadata\":{\"filename\":"); jb_str(&j, b->name);
    jb_cat(&j, ",\"title\":"); jb_str(&j, b->title);
    jb_cat(&j, ",\"authors\":"); jb_str(&j, b->authors);
    jb_cat(&j, "}");
    /* crosspoint-sync acepta cuándo se leyó: así una posición vieja no pasa por nueva */
    int code = 404;
    if (!ks_stock) {
        char ts[40];
        snprintf(ts, sizeof ts, ",\"timestamp\":%ld}", b->ts);
        JBuf v = { 0 };
        jb_cat(&v, j.s);
        jb_cat(&v, ts);
        code = ks_http(c, "PUT", "/api/v1/progress", v.s);
        free(v.s);
        free(ks_slurp(NULL));
        if (code == 404) ks_stock = 1;
    }
    if (ks_stock) {
        /* un servidor kosync normal le pone la hora de ahora: solo lo leído desde que se conectó */
        if (b->ts <= ks_since) { free(j.s); b->pushed = b->ts; return 204; }
        jb_cat(&j, "}");
        code = ks_http(c, "PUT", "/syncs/progress", j.s);
        free(ks_slurp(NULL));
    }
    free(j.s);
    if (code != 200) return code;
    b->pushed = b->ts;
    md5_str(b->cfi, b->synced);
    b->moved = 0;
    return 200;
}

/* ---------- subrayados ---------- */
/* ---------- traer los subrayados de tus otros lectores ----------
 * Los que hiciste en el mini lector (o en otro) llegan aquí como subrayados del PocketBook: se
 * traduce su posición en el capítulo al CFI del lector (common/posicion.h) y se guardan en
 * books.db como los suyos. KS_PULLED recuerda cuáles son, para subirlos con su id de siempre
 * (si les pones nota o los borras aquí, cambian también allí) y para quitarlos si los borras allí. */
static void ks_log(const char *fmt, ...);
typedef struct { char id[72], doc[33]; long oid; int live; } KsPulled;
static KsPulled *pl;
static int npl, pl_loaded;

static void ks_load_pulled(void)
{
    if (pl_loaded) return;
    pl_loaded = 1;
    free(pl);
    pl = NULL;
    npl = 0;
    FILE *f = fopen(KS_PULLED, "r");
    char line[200];
    while (f && fgets(line, sizeof line, f)) {
        pl = realloc(pl, (npl + 1) * sizeof *pl);
        memset(&pl[npl], 0, sizeof *pl);
        if (sscanf(line, "%71s\t%32s\t%ld", pl[npl].id, pl[npl].doc, &pl[npl].oid) == 3) npl++;
    }
    if (f) fclose(f);
}

static void ks_save_pulled(void)
{
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.nuevo", KS_PULLED);
    FILE *o = fopen(tmp, "w");
    if (!o) return;
    for (int i = 0; i < npl; i++) fprintf(o, "%s\t%s\t%ld\n", pl[i].id, pl[i].doc, pl[i].oid);
    fclose(o);
    rename(tmp, KS_PULLED);
}

static const char *ks_pulled_id(long oid)
{
    ks_load_pulled();
    for (int i = 0; i < npl; i++) if (pl[i].oid == oid) return pl[i].id;
    return NULL;
}
static KsPulled *ks_pulled_by_id(const char *id)
{
    for (int i = 0; i < npl; i++) if (!strcmp(pl[i].id, id)) return &pl[i];
    return NULL;
}

static long sq_long(sqlite3 *db, const char *sql, const char *arg)
{
    sqlite3_stmt *st;
    long v = -1;
    if (sq.prepare(db, sql, -1, &st, NULL)) return -1;
    sq.bind_text(st, 1, arg, -1, (void (*)(void *))-1);
    if (sq.step(st) == SQ_ROW) v = (long)sq.integer(st, 0);
    sq.finalize(st);
    return v;
}

static void ks_uuid(char *out)
{
    unsigned char r[16] = { 0 };
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(r, 1, 16, f) != 16) { srand((unsigned)time(NULL) ^ (unsigned)getpid()); for (int i = 0; i < 16; i++) r[i] = (unsigned char)rand(); }
    if (f) fclose(f);
    r[6] = (r[6] & 0x0F) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    sprintf(out, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
            r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* La nota como la guarda el lector: {"text":"<div>…</div>"} con el texto escapado */
static void ks_note_json(JBuf *j, const char *note)
{
    JBuf h = { 0 };
    jb_cat(&h, "<div>");
    for (const char *p = note; *p; p++) {
        if (*p == '<') jb_cat(&h, "&lt;");
        else if (*p == '>') jb_cat(&h, "&gt;");
        else if (*p == '&') jb_cat(&h, "&amp;");
        else if (*p == '\n') jb_cat(&h, "</div><div>");
        else jb_put(&h, p, 1);
    }
    jb_cat(&h, "</div>");
    jb_cat(j, "{\"text\":");
    jb_str(j, h.s);
    jb_cat(j, "}");
    free(h.s);
}

/* Un subrayado de otro lector, a books.db. Devuelve su OID, o -1. */
static long ks_insert_mark(sqlite3 *books, const KsBook *b, const char *begin, const char *end,
                           const char *text, const char *note, long created)
{
    char uuid[40];
    ks_uuid(uuid);
    if (sq_run(books, "insert into Items (ParentID, TypeID, State, TimeAlt, HashUUID) values (?, 4, 0, ?, ?)", "iis",
               (long long)b->oid, (long long)created, uuid) != 1) return -1;
    long oid = sq_long(books, "select OID from Items where HashUUID = ?", uuid);
    if (oid < 0) return -1;
    JBuf q = { 0 }, a = { 0 }, n = { 0 };
    char num[40];
    jb_cat(&a, "{\"anchor\":"); jb_str(&a, begin);
    snprintf(num, sizeof num, ",\"created\":%ld}", created); jb_cat(&a, num);
    jb_cat(&q, "{\"begin\":"); jb_str(&q, begin);
    jb_cat(&q, ",\"end\":"); jb_str(&q, end);
    jb_cat(&q, ",\"text\":"); jb_str(&q, text); jb_cat(&q, "}");
    if (note[0]) ks_note_json(&n, note);
    const char *names[] = { "bm.book_mark", "bm.type", "bm.quotation", "bm.color", "bm.note" };
    const char *vals[] = { a.s, note[0] ? "note" : "highlight", q.s, "yellow", note[0] ? n.s : NULL };
    int ok = 1;
    for (int i = 0; i < 5 && ok; i++) {
        if (!vals[i]) continue;
        ok = sq_run(books, "insert into Tags (ItemID, TagID, Val, TimeEdt) values (?, (select OID from TagNames where TagName = ?), ?, ?)",
                    "issi", (long long)oid, names[i], vals[i], (long long)created) == 1;
    }
    free(a.s); free(q.s); free(n.s);
    if (!ok) {   /* a medias no sirve: fuera */
        sq_run(books, "delete from Tags where ItemID = ?", "i", (long long)oid);
        sq_run(books, "delete from Items where OID = ?", "i", (long long)oid);
        return -1;
    }
    return oid;
}

static const KsBook *ks_epub_for(const char *doc)
{
    for (int i = 0; i < nbk; i++) {
        size_t l = strlen(bk[i].path);
        if (!strcmp(bk[i].doc, doc) && l > 5 && !strcasecmp(bk[i].path + l - 5, ".epub")) return &bk[i];
    }
    return NULL;
}

static int ks_pull_marks(sqlite3 *books, const KsCfg *c, int *code)
{
    ks_load_pulled();
    int r = ks_http(c, "GET", "/api/v1/clippings", NULL);
    long len = 0;
    char *s = ks_slurp(&len);
    if (r != 200 || !s) { free(s); if (*code == 200 && r != 200) *code = r; return 0; }
    int cap = 64 + (int)(len / 3);
    JTok *t = malloc(cap * sizeof *t);
    int k = json_parse(s, (int)len, t, cap), its = k > 0 ? json_key(s, t, k, 0, "items") : -1;
    if (its < 0) { free(t); free(s); return 0; }
    /* qué libros tienen subrayados nuevos de otro lector, y cuáles de los traídos siguen vivos */
    char (*docs)[33] = NULL;
    int nd = 0;
    for (int i = 0; i < npl; i++) pl[i].live = 0;
    for (int i = 0; i < t[its].size; i++) {
        int o = json_at(t, k, its, i), ki = json_key(s, t, k, o, "id"), kd = json_key(s, t, k, o, "document");
        char id[72] = "", doc[40] = "";
        if (ki < 0 || kd < 0) continue;
        json_str(s, &t[ki], id, sizeof id);
        json_str(s, &t[kd], doc, sizeof doc);
        KsPulled *p = ks_pulled_by_id(id);
        if (p) { p->live = 1; continue; }
        if (!strncmp(id, "pb-", 3) || !strncmp(id, "pbw-", 4) || strlen(doc) != 32 || !ks_epub_for(doc)) continue;
        int seen = 0;
        for (int d = 0; d < nd && !seen; d++) seen = !strcmp(docs[d], doc);
        if (!seen) { docs = realloc(docs, (nd + 1) * sizeof *docs); snprintf(docs[nd++], 33, "%s", doc); }
    }
    free(t);
    free(s);
    int got = 0, changed = 0;
    /* borrados en el otro lector: aquí también (como los borra el propio lector) */
    for (int i = 0; i < npl; ) {
        if (pl[i].live) { i++; continue; }
        sq_run(books, "update Items set State = 2 where OID = ? and TypeID = 4", "i", (long long)pl[i].oid);
        pl[i] = pl[--npl];
        changed = 1;
    }
    for (int d = 0; d < nd; d++) {
        const KsBook *b = ks_epub_for(docs[d]);
        char path[160];
        snprintf(path, sizeof path, "/api/v1/clippings/%s?cursor=0&limit=500", docs[d]);
        if (ks_http(c, "GET", path, NULL) != 200) continue;
        s = ks_slurp(&len);
        if (!s) continue;
        cap = 64 + (int)(len / 3);
        t = malloc(cap * sizeof *t);
        k = json_parse(s, (int)len, t, cap);
        its = k > 0 ? json_key(s, t, k, 0, "items") : -1;
        for (int i = 0; its >= 0 && i < t[its].size; i++) {
            int o = json_at(t, k, its, i);
            int ki = json_key(s, t, k, o, "id"), kso = json_key(s, t, k, o, "start_offset"), keo = json_key(s, t, k, o, "end_offset");
            int kt = json_key(s, t, k, o, "text"), kn = json_key(s, t, k, o, "note");
            if (ki < 0 || kso < 0 || keo < 0 || kt < 0 || t[kso].type != J_PRIM || s[t[kso].start] == 'n') continue;
            if (json_num_key(s, t, k, o, "deleted")) continue;
            char id[72];
            json_str(s, &t[ki], id, sizeof id);
            if (!strncmp(id, "pb-", 3) || !strncmp(id, "pbw-", 4) || ks_pulled_by_id(id)) continue;
            char begin[500], end[500];
            int spine = (int)json_num_key(s, t, k, o, "spine");
            if (po_range_cfi(b->path, spine, (long)json_num(s, &t[kso]), (long)json_num(s, &t[keo]), begin, end, sizeof begin)) continue;
            char *text = json_strdup(s, &t[kt]);
            char *note = kn >= 0 && t[kn].type == J_STR ? json_strdup(s, &t[kn]) : strdup("");
            long created = (long)json_num_key(s, t, k, o, "created_at");
            if (created <= 0) created = (long)time(NULL);
            long oid = text && text[0] ? ks_insert_mark(books, b, begin, end, text, note ? note : "", created) : -1;
            if (oid >= 0) {
                pl = realloc(pl, (npl + 1) * sizeof *pl);
                memset(&pl[npl], 0, sizeof *pl);
                snprintf(pl[npl].id, sizeof pl[npl].id, "%s", id);
                snprintf(pl[npl].doc, sizeof pl[npl].doc, "%s", docs[d]);
                pl[npl].oid = oid;
                pl[npl].live = 1;
                npl++;
                got++;
                changed = 1;
                ks_log("subrayado traído de otro lector a «%s»", b->name);
            }
            free(text);
            free(note);
        }
        free(t);
        free(s);
    }
    free(docs);
    if (changed) ks_save_pulled();
    return got;
}

typedef struct { char id[72], doc[33], h[36]; int seen; } KsMark;   /* h: MD5 y «+» si tenía nota */
typedef struct { char doc[33]; JBuf j; int n; } KsBatch;

/* El texto de {"text": …} (o el valor tal cual si no es JSON), sin las etiquetas HTML de las notas. */
/* Un campo de texto de un JSON (malloc; "" si no está) */
static char *ks_field(const char *v, const char *key)
{
    int len = (int)strlen(v), cap = 16 + len / 4;
    JTok *t = malloc(cap * sizeof *t);
    int k = json_parse(v, len, t, cap), x = k > 0 ? json_key(v, t, k, 0, key) : -1;
    char *r = x >= 0 ? json_strdup(v, &t[x]) : strdup("");
    free(t);
    return r;
}

static char *ks_plain(const char *v, int is_json)
{
    char *raw;
    if (is_json) {
        int len = (int)strlen(v), cap = 16 + len / 4;
        JTok *t = malloc(cap * sizeof *t);
        int k = json_parse(v, len, t, cap), x = k > 0 ? json_key(v, t, k, 0, "text") : -1;
        raw = x >= 0 ? json_strdup(v, &t[x]) : strdup("");
        free(t);
    } else raw = strdup(v);
    char *w = raw;
    for (const char *r = raw; *r; ) {
        if (*r == '<') {
            if (!strncasecmp(r, "<br", 3) || !strncasecmp(r, "</div", 5) || !strncasecmp(r, "</p", 3)) { if (w > raw && w[-1] != '\n') *w++ = '\n'; }
            while (*r && *r != '>') r++;
            if (*r) r++;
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
    while (w > raw && (w[-1] == '\n' || w[-1] == ' ')) *--w = 0;
    char *b = raw;
    while (*b == '\n' || *b == ' ') b++;
    memmove(raw, b, strlen(b) + 1);
    return raw;
}

static KsBatch *ks_batch(KsBatch **bs, int *nb, const char *doc)
{
    for (int i = 0; i < *nb; i++) if (!strcmp((*bs)[i].doc, doc) && (*bs)[i].n < 50) return &(*bs)[i];
    *bs = realloc(*bs, (*nb + 1) * sizeof **bs);
    KsBatch *b = &(*bs)[(*nb)++];
    memset(b, 0, sizeof *b);
    snprintf(b->doc, sizeof b->doc, "%s", doc);
    jb_cat(&b->j, "{\"items\":[");
    return b;
}

/* Sube los subrayados nuevos o cambiados y borra en tu cuenta los que ya no están. Devuelve cuántos. */
static int ks_marks(sqlite3 *books, const KsCfg *c, int *code)
{
    KsMark *m = NULL;
    int nm = 0, cap = 0;
    FILE *f = fopen(KS_MARKS, "r");
    char line[200];
    while (f && fgets(line, sizeof line, f)) {
        if (nm == cap) { cap = cap ? cap * 2 : 64; m = realloc(m, cap * sizeof *m); }
        memset(&m[nm], 0, sizeof *m);
        if (sscanf(line, "%71s\t%32s\t%35s", m[nm].id, m[nm].doc, m[nm].h) == 3) nm++;
    }
    if (f) fclose(f);
    int prev = nm;

    const char *sql =
        "select i.ParentID, i.State, "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.type'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.quotation'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.note'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.book_mark'), "
        "(select t.Val from Tags t join TagNames n on n.OID = t.TagID where t.ItemID = i.OID and n.TagName = 'bm.color'), "
        "i.OID "
        "from Items i where i.TypeID = 4";
    sqlite3_stmt *st;
    if (sq.prepare(books, sql, -1, &st, NULL)) { free(m); return 0; }
    char (*base)[3][72] = NULL;   /* traídos de otro lector que aún no estaban: se apuntan sin mandarlos */
    int nbase = 0;
    KsBatch *bs = NULL;
    int nb = 0;
    char (*pend)[2][72] = NULL;   /* por cada línea de lote: id y nuevo MD5 ("" = borrado) */
    char (*pdoc)[33] = NULL;
    int *pbat = NULL, np = 0;
    while (sq.step(st) == SQ_ROW) {
        long parent = sq.integer(st, 0);
        int gone = sq.integer(st, 1) == 2;   /* el lector deja los borrados con State 2 */
        const char *type = sq_col(st, 2), *quote = sq_col(st, 3), *note = sq_col(st, 4), *anchor = sq_col(st, 5), *color = sq_col(st, 6);
        if (strcmp(type, "highlight") && strcmp(type, "note")) continue;
        KsBook *b = NULL;
        for (int i = 0; i < nbk && !b; i++) if (bk[i].oid == parent) b = &bk[i];
        if (!b) continue;
        char *text = ks_plain(quote, 1);
        int def = ep_dict_def(anchor, note);   /* palabra guardada desde el diccionario: va la palabra, sin la definición */
        if (!text[0] || strlen(text) > 4000) { free(text); continue; }
        long created = 0;
        const char *cr = strstr(anchor, "\"created\"");
        if (cr && (cr = strchr(cr, ':'))) created = atol(cr + 1);
        char *nt = note[0] && !def ? ks_plain(note, note[0] == '{') : strdup("");
        if (strlen(nt) > 4000) nt[4000] = 0;
        char key[4200], id[72], hex[33], h[36];
        snprintf(key, sizeof key, "%ld\t%s", created, text);
        md5_str(key, hex);
        const char *pid = ks_pulled_id(sq.integer(st, 7));   /* de otro lector: con su id de siempre */
        if (pid) snprintf(id, sizeof id, "%s", pid);
        /* las palabras, con su propio id: la 2.15.1 retiró algunas de tu cuenta y el servidor no revive un id borrado */
        else snprintf(id, sizeof id, ep_dict_word(text, anchor, note) ? "pbw-%s" : "pb-%s", hex);
        snprintf(key, sizeof key, "%s\x1f%s\x1f%s\x1f" "2", text, nt, color);   /* 2: con su posición en el texto */
        md5_str(key, h);
        if (nt[0]) strcat(h, "+");
        KsMark *old = NULL;
        for (int i = 0; i < prev && !old; i++) if (!strcmp(m[i].id, id)) old = &m[i];
        if (old) old->seen = 1;
        if (pid && !old && !gone) {   /* recién traído: ya está igual en tu cuenta */
            base = realloc(base, (nbase + 1) * sizeof *base);
            snprintf(base[nbase][0], 72, "%s", id);
            snprintf(base[nbase][1], 72, "%s", b->doc);
            snprintf(base[nbase][2], 72, "%s", h);
            nbase++;
            free(text);
            free(nt);
            continue;
        }
        int send = gone ? old != NULL : !old || strcmp(old->h, h);
        if (send) {
            KsBatch *bt = ks_batch(&bs, &nb, b->doc);
            if (bt->n++) jb_cat(&bt->j, ",");
            jb_cat(&bt->j, "{\"id\":"); jb_str(&bt->j, id);
            if (gone) jb_cat(&bt->j, ",\"deleted\":1}");
            else {
                int spine = 0;
                const char *cf = strstr(quote, "epubcfi(/6/");
                if (cf) { spine = atoi(cf + 11) / 2 - 1; if (spine < 0) spine = 0; }
                /* dónde está en el texto, para que CrossPoint lo pinte (si no, solo sale en la lista) */
                char num[160], *qb = ks_field(quote, "begin"), *qe = ks_field(quote, "end");
                long so = -1, eo = -1;
                int sp;
                if (qb && qe && po_cfi_range(b->path, qb, qe, &sp, &so, &eo)) so = eo = -1;
                else if (so >= 0) {
                    spine = sp;
                    /* una palabra suelta: el lector incluye la coma de detrás */
                    long cps = 0;
                    for (const unsigned char *u = (const unsigned char *)text; *u; u++) if ((*u & 0xC0) != 0x80) cps++;
                    if (!def && !strpbrk(text, " \t\n") && eo - so > cps) eo = so + cps;   /* la del diccionario puede ser otra forma (hesitar/hesitaba) */
                }
                free(qb);
                free(qe);
                int l = snprintf(num, sizeof num, ",\"spine\":%d,\"created_at\":%ld", spine, created);
                if (so >= 0) snprintf(num + l, sizeof num - l, ",\"start_offset\":%ld,\"end_offset\":%ld", so, eo);
                jb_cat(&bt->j, num);
                snprintf(num, sizeof num, ",\"text\":");
                jb_cat(&bt->j, num); jb_str(&bt->j, text);
                /* sin nota aquí: no se manda, para no pisar la que pusiste en la web; solo si la has
                 * borrado en este lector (antes la tenía) se quita también en tu cuenta */
                if (nt[0]) { jb_cat(&bt->j, ",\"note\":"); jb_str(&bt->j, nt); }
                else if (old && strchr(old->h, '+')) jb_cat(&bt->j, ",\"note\":null");
                if (color[0]) { jb_cat(&bt->j, ",\"color\":"); jb_str(&bt->j, color); }
                jb_cat(&bt->j, "}");
            }
            pend = realloc(pend, (np + 1) * sizeof *pend);
            pdoc = realloc(pdoc, (np + 1) * sizeof *pdoc);
            pbat = realloc(pbat, (np + 1) * sizeof *pbat);
            pbat[np] = (int)(bt - bs);
            snprintf(pend[np][0], 72, "%s", id);
            snprintf(pend[np][1], 72, "%s", gone ? "" : h);
            snprintf(pdoc[np], 33, "%s", b->doc);
            np++;
        }
        free(text);
        free(nt);
    }
    sq.finalize(st);
    /* los que ya no están en el lector (el libro borrado, por ejemplo) */
    for (int i = 0; i < prev; i++) {
        if (m[i].seen) continue;
        KsBatch *bt = ks_batch(&bs, &nb, m[i].doc);
        if (bt->n++) jb_cat(&bt->j, ",");
        jb_cat(&bt->j, "{\"id\":"); jb_str(&bt->j, m[i].id); jb_cat(&bt->j, ",\"deleted\":1}");
        pend = realloc(pend, (np + 1) * sizeof *pend);
        pdoc = realloc(pdoc, (np + 1) * sizeof *pdoc);
        pbat = realloc(pbat, (np + 1) * sizeof *pbat);
        pbat[np] = (int)(bt - bs);
        snprintf(pend[np][0], 72, "%s", m[i].id);
        pend[np][1][0] = 0;
        snprintf(pdoc[np], 33, "%s", m[i].doc);
        np++;
    }
    int sent = 0;
    char *ok = calloc(np ? np : 1, 1);
    for (int i = 0; i < nb; i++) {
        jb_cat(&bs[i].j, "]}");
        char path[120];
        snprintf(path, sizeof path, "/api/v1/clippings/%s", bs[i].doc);
        int r = ks_http(c, "PUT", path, bs[i].j.s);
        free(ks_slurp(NULL));
        free(bs[i].j.s);
        if (r != 200) { if (*code == 200) *code = r; continue; }
        for (int p = 0; p < np; p++) if (pbat[p] == i) { ok[p] = 1; if (pend[p][1][0]) sent++; }
    }
    if (np || nbase) {
        /* el estado: lo de antes que sigue igual, más lo que ha subido bien */
        char tmp[300];
        snprintf(tmp, sizeof tmp, "%s.nuevo", KS_MARKS);
        FILE *o = fopen(tmp, "w");
        if (o) {
            for (int i = 0; i < prev; i++) {
                int touched = -1;
                for (int p = 0; p < np && touched < 0; p++) if (!strcmp(pend[p][0], m[i].id)) touched = p;
                if (touched < 0 || !ok[touched]) fprintf(o, "%s\t%s\t%s\n", m[i].id, m[i].doc, m[i].h);
            }
            for (int p = 0; p < np; p++) if (ok[p] && pend[p][1][0]) fprintf(o, "%s\t%s\t%s\n", pend[p][0], pdoc[p], pend[p][1]);
            for (int p = 0; p < nbase; p++) fprintf(o, "%s\t%s\t%s\n", base[p][0], base[p][1], base[p][2]);
            fclose(o);
            rename(tmp, KS_MARKS);
        }
    }
    free(ok); free(pend); free(pdoc); free(pbat); free(bs); free(m); free(base);
    return sent;
}

/* ---------- bajar ---------- */
static int ks_apply(sqlite3 *books, sqlite3 *explorer, KsBook *b, const char *xp, double pct, long ts)
{
    char cfi[600];
    if (po_xpath_to_cfi(b->path, xp, cfi, sizeof cfi)) return 0;
    char pv[32];
    snprintf(pv, sizeof pv, "%.6f", pct);
    const char *pos_tag = "(select OID from TagNames where TagName = 'doc.last_read_position')";
    const char *pct_tag = "(select OID from TagNames where TagName = 'doc.read_progress')";
    char sql[400];
    int ok = 1;
    const char *vals[2] = { cfi, pv }, *tags[2] = { pos_tag, pct_tag };
    for (int i = 0; i < 2; i++) {
        snprintf(sql, sizeof sql, "update Tags set Val = ?, TimeEdt = ? where ItemID = ? and TagID = %s", tags[i]);
        int r = sq_run(books, sql, "sii", vals[i], (long long)ts, (long long)b->oid);
        if (r == 0) {
            snprintf(sql, sizeof sql, "insert into Tags (ItemID, TagID, Val, TimeEdt) values (?, %s, ?, ?)", tags[i]);
            r = sq_run(books, sql, "isi", (long long)b->oid, vals[i], (long long)ts);
        }
        if (r < 0) ok = 0;
    }
    if (explorer) {
        char p[40];
        snprintf(p, sizeof p, "%.6f", pct);
        char q[700];
        snprintf(q, sizeof q,
                 "update books_settings set position = ?, position_ts = ?, "
                 "cpage = case when npage > 0 then max(1, cast(round(%s * npage) as integer)) else cpage end "
                 "where bookid in (select f.book_id from files f join folders fo on fo.id = f.folder_id where fo.name = ? and f.filename = ?)", p);
        sq_run(explorer, q, "siss", cfi, (long long)ts, b->folder, b->name);
    }
    if (!ok) return 0;
    snprintf(b->cfi, sizeof b->cfi, "%s", cfi);
    b->ts = b->pushed = b->applied = ts;   /* lo traído no se vuelve a subir */
    b->pct = pct;
    md5_str(cfi, b->synced);
    b->moved = 0;
    return 1;
}

static void ks_log(const char *fmt, ...)
{
    FILE *f = fopen(KS_DIR "/lectores.log", "a");
    if (!f) return;
    time_t t = time(NULL);
    char when[32];
    strftime(when, sizeof when, "%d/%m %H:%M:%S", localtime(&t));
    fprintf(f, "%s  %s  ", when, lectores_ui ? "app" : "fondo");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* ¿Tiene el lector este libro abierto? Si lo tiene, al volver a él seguiría en la página que guarda en
 * memoria y al cerrarlo escribiría esa. En la app se cierra (guarda su página y se vuelve a leer la de
 * la base de datos); en el proceso de fondo, sin InkView, se deja para la próxima vez.
 * Devuelve 1 si se puede escribir la posición, 2 si se acaba de cerrar. */
static int ks_book_free(const KsBook *b)
{
#ifndef KOSYNC_TEST
    if (lectores_ui) {
        int list[64], n = GetTaskList(list, 64), closed = 0;
        for (int i = 0; i < n; i++) {
            taskinfo *ti = GetTaskInfo(list[i]);
            for (int j = 0; ti && j < ti->nsubtasks; j++) {
                const char *bp = ti->subtasks[j].book;
                if (!bp || !*bp || !strstr(bp, b->name)) continue;
                ks_log("«%s» abierto en %s (tarea %d.%d): se cierra", b->name, ti->appname ? ti->appname : "?", list[i], ti->subtasks[j].id);
                CloseTask(list[i], ti->subtasks[j].id, 0);
                closed = 1;
            }
        }
        if (closed) { sleep(2); return 2; }   /* que guarde su página antes de escribir la nueva */
        return 1;
    }
    /* sin InkView: ¿algún proceso con el libro en su línea de órdenes? */
    DIR *d = opendir("/proc");
    struct dirent *e;
    int open = 0;
    while (d && !open && (e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char p[64], cmd[1024];
        snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(p, "r");
        size_t n = f ? fread(cmd, 1, sizeof cmd - 1, f) : 0;
        if (f) fclose(f);
        for (size_t i = 0; i < n; i++) if (!cmd[i]) cmd[i] = ' ';
        cmd[n] = 0;
        if (strstr(cmd, b->name)) { open = 1; ks_log("«%s» abierto (%s): se deja para cuando abras Pockit", b->name, cmd); }
    }
    if (d) closedir(d);
    return !open;
#else
    return 1;
#endif
}

/* Una posición de otro lector: ¿es más nueva que la de aquí? Entonces se aplica. */
static int ks_take(sqlite3 *books, sqlite3 *explorer, const KsCfg *c, const char *s, const JTok *t, int n, int obj, int *took)
{
    char doc[80] = "", xp[600] = "", dev[80] = "";
    int k;
    if ((k = json_key(s, t, n, obj, "device_id")) >= 0) json_str(s, &t[k], dev, sizeof dev);
    if (!strcmp(dev, c->device_id)) return 0;
    if ((k = json_key(s, t, n, obj, "progress")) >= 0) json_str(s, &t[k], xp, sizeof xp);
    long ts = (long)json_num_key(s, t, n, obj, "timestamp");
    double pct = json_num_key(s, t, n, obj, "percentage");
    KsBook *b = NULL;
    if ((k = json_key(s, t, n, obj, "document")) >= 0) { json_str(s, &t[k], doc, sizeof doc); b = ks_find(doc); }
    int al = json_key(s, t, n, obj, "aliases");
    for (int i = 0; !b && al >= 0 && i < t[al].size; i++) {
        int a = json_at(t, n, al, i);
        if (a >= 0) { json_str(s, &t[a], doc, sizeof doc); b = ks_find(doc); }
    }
    /* más nueva que la última sincronización, y que lo leído aquí (si has leído aquí desde entonces) */
    if (!b || !xp[0] || ts <= b->applied || ts <= b->pushed || (b->moved && ts <= b->ts)) return 0;
    int fr = ks_book_free(b);
    if (!fr) return 0;
    if (fr == 2) {   /* al cerrarlo ha guardado su página: si has leído aquí, gana lo tuyo y se subirá */
        sqlite3_stmt *st;
        const char *q = "select Val, TimeEdt from Tags where ItemID = ? and TagID = (select OID from TagNames where TagName = 'doc.last_read_position')";
        if (!sq.prepare(books, q, -1, &st, NULL)) {
            sq.bind_int(st, 1, b->oid);
            if (sq.step(st) == SQ_ROW) {
                char hex[33];
                snprintf(b->cfi, sizeof b->cfi, "%s", sq_col(st, 0));
                b->ts = sq.integer(st, 1);
                md5_str(b->cfi, hex);
                b->moved = strcmp(hex, b->synced) != 0;
            }
            sq.finalize(st);
        }
        if (b->moved) { ks_log("«%s»: has leído aquí, se queda %s", b->name, b->cfi); return 0; }
    }
    if (ks_apply(books, explorer, b, xp, pct, ts)) { (*took)++; ks_log("«%s» → %s", b->name, b->cfi); return 1; }
    return 0;
}

static void ks_note(const char *msg)
{
    FILE *f = fopen(KS_LAST, "w");
    if (f) { fprintf(f, "%ld\t%s\n", (long)time(NULL), msg); fclose(f); }
}

long lectores_last(char *msg, size_t n)
{
    FILE *f = fopen(KS_LAST, "r");
    char line[400] = "";
    long t = 0;
    if (f) { if (fgets(line, sizeof line, f)) t = atol(line); fclose(f); }
    char *tab = strchr(line, '\t');
    snprintf(msg, n, "%s", tab ? tab + 1 : "");
    msg[strcspn(msg, "\n")] = 0;
    return t;
}

/* ---------- días leídos ----------
 * El servidor cuenta un día como leído si ese día avanzó la página de un libro en cualquiera de tus
 * lectores (también este, porque Pockit sube su página). Se guarda su mapa de días (un bit por día,
 * hacia atrás desde hoy) para pintar la semana sin red. */
static long ks_days_since_2000(int y, int m, int d)   /* días desde el 1/1/2000 de una fecha */
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468 - 10957;
}

static void ks_fetch_days(const KsCfg *c)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char path[120];
    snprintf(path, sizeof path, "/api/v1/stats/overview?tz=%ld&days=400", -(long)tm.tm_gmtoff / 60);
    if (ks_http(c, "GET", path, NULL) != 200) { free(ks_slurp(NULL)); return; }
    long len = 0;
    char *s = ks_slurp(&len);
    JTok t[64];
    int k = s ? json_parse(s, (int)len, t, 64) : -1, h = k > 0 ? json_key(s, t, k, 0, "history_b64") : -1;
    if (h >= 0) {
        long anchor = (long)json_num_key(s, t, k, 0, "anchor_day");
        char *b64 = json_strdup(s, &t[h]);
        FILE *f = fopen(KS_DAYS ".nuevo", "w");
        if (f && b64) { fprintf(f, "%ld\t%s\n", anchor, b64); fclose(f); rename(KS_DAYS ".nuevo", KS_DAYS); }
        else if (f) fclose(f);
        free(b64);
    }
    free(s);
}

/* ¿Leíste ese día (su comienzo, hora local) en alguno de tus lectores? */
int lectores_day(long day_start)
{
    static unsigned char bits[512];
    static int nbits = -1;
    static long anchor, loaded;
    struct stat st;
    if (stat(KS_DAYS, &st)) return 0;
    if (nbits < 0 || st.st_mtime != loaded) {
        nbits = 0;
        loaded = st.st_mtime;
        FILE *f = fopen(KS_DAYS, "r");
        char line[1200] = "";
        if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
        char *tab = strchr(line, '\t');
        if (!tab) return 0;
        anchor = atol(line);
        static const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        unsigned v = 0;
        int nb = 0;
        for (char *p = tab + 1; *p && *p != '=' && *p != '\n' && nbits < (int)sizeof bits; p++) {
            const char *q = strchr(A, *p);
            if (!q) continue;
            v = v << 6 | (unsigned)(q - A);
            nb += 6;
            if (nb >= 8) { nb -= 8; bits[nbits++] = (unsigned char)(v >> nb); }
        }
    }
    time_t t = day_start;
    struct tm tm;
    localtime_r(&t, &tm);
    long n = anchor - ks_days_since_2000(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return n >= 0 && n < nbits * 8L && (bits[n / 8] >> (n % 8) & 1);
}

/* Sube lo que has leído aquí y trae lo que has leído en otro lector. 1 si fue bien. */
/* La app y el proceso de fondo pueden querer sincronizar a la vez (cierras un libro con Pockit
 * abierto): uno espera al otro, y cada vez se vuelve a leer lo que ya se trajo. */
static int lectores_sync_locked(char *out, size_t n);
int lectores_sync(char *out, size_t n)
{
    mkdir(KS_DIR, 0755);
    int lk = open(KS_DIR "/lectores.lock", O_CREAT | O_RDWR, 0644);
    if (lk >= 0) flock(lk, LOCK_EX);
    pl_loaded = 0;
    int r = lectores_sync_locked(out, n);
    if (lk >= 0) { flock(lk, LOCK_UN); close(lk); }
    return r;
}

static int lectores_sync_locked(char *out, size_t n)
{
    KsCfg c;
    if (!ks_cfg(&c)) { snprintf(out, n, "%s", T("Conecta tus otros lectores desde pockit.yous.dev.")); return 0; }
    if (!sq_load()) { snprintf(out, n, "%s", T("No se pudo abrir la biblioteca del lector.")); return 0; }
    mkdir(KS_DIR, 0755);
    sqlite3 *books = sq_db(KS_BOOKSDB), *explorer = sq_db(KS_EXPLORER);
    if (!books || ks_books(books, c.content_id) < 0) {
        if (books) sq.close(books);
        if (explorer) sq.close(explorer);
        snprintf(out, n, "%s", T("No se pudo abrir la biblioteca del lector."));
        return 0;
    }
    ks_load_state();
    ks_stock = 0;
    int up = 0, down = 0;
    /* primero bajar: si otro lector va por delante, eso manda */
    int code = 0, more = 1, rounds = 0;
    while (more && rounds++ < 20) {
        char path[200];
        snprintf(path, sizeof path, "/api/v1/progress/changes?since=%ld&limit=50&device=%s", ks_cursor, c.device_id);
        code = ks_http(&c, "GET", path, NULL);
        long len = 0;
        char *s = ks_slurp(&len);
        more = 0;
        if (code == 200 && s) {
            int cap = 64 + (int)(len / 8);
            JTok *t = malloc(cap * sizeof *t);
            int k = json_parse(s, (int)len, t, cap);
            int ch = k > 0 ? json_key(s, t, k, 0, "changes") : -1;
            for (int i = 0; ch >= 0 && i < t[ch].size; i++) ks_take(books, explorer, &c, s, t, k, json_at(t, k, ch, i), &down);
            if (k > 0) { ks_cursor = (long)json_num_key(s, t, k, 0, "cursor"); int m = json_key(s, t, k, 0, "more"); more = m >= 0 && json_true(s, &t[m]); }
            free(t);
        }
        free(s);
    }
    /* con un servidor kosync normal, los últimos libros uno a uno; con crosspoint-sync, solo los que
     * aún no se habían preguntado nunca (un libro recién llegado no sale en los cambios) */
    if (code == 404) ks_stock = 1;
    if (code == 404 || code == 200) {
        int all = code == 404;
        code = 200;
        for (int i = 0, asked = 0; i < nbk && asked < KS_RECENT; i++) {
            KsBook *b = &bk[i];
            if ((i && !strcmp(b->doc, bk[i - 1].doc)) || (!all && (b->pushed || b->applied))) continue;
            asked++;
            char path[120];
            snprintf(path, sizeof path, "/syncs/progress/%s", b->doc);
            int r = ks_http(&c, "GET", path, NULL);
            long len = 0;
            char *s = ks_slurp(&len);
            if (r == 200 && s) { JTok t[48]; int k = json_parse(s, (int)len, t, 48); if (k > 0) ks_take(books, explorer, &c, s, t, k, 0, &down); }
            free(s);
            if (r != 200) { code = r; break; }
            if (!b->applied) b->applied = 1;   /* ya preguntado */
        }
    }
    if (code == 200) {
        for (int i = 0; i < nbk; i++) {
            KsBook *b = &bk[i];
            if (!b->cfi[0] || b->ts <= b->pushed) continue;
            if (!b->moved) continue;   /* la misma página, guardada otra vez: no es lectura */
            int r = ks_push(&c, b);
            if (r == 200) up++;
            else if (r != 204) { code = r; break; }
        }
    }
    ks_save_state();
    int marks = 0;
    int pulled = 0;
    if (code == 200 && !ks_stock) { pulled = ks_pull_marks(books, &c, &code); marks = ks_marks(books, &c, &code); ks_fetch_days(&c); }
    sq.close(books);
    if (explorer) sq.close(explorer);
    int ok = code == 200;
    if (ok && !up && !down && !marks && !pulled) snprintf(out, n, "%s", T("Tus lectores van por la misma página"));
    else if (ok) {
        char a[80] = "", b[80] = "", h[80] = "";
        if (up) snprintf(a, sizeof a, up == 1 ? T("1 libro enviado") : T("%d libros enviados"), up);
        if (down) snprintf(b, sizeof b, down == 1 ? T("1 libro al día con tu otro lector") : T("%d libros al día con tus otros lectores"), down);
        char g[80] = "";
        if (marks) snprintf(h, sizeof h, marks == 1 ? T("1 subrayado enviado") : T("%d subrayados enviados"), marks);
        if (pulled) snprintf(g, sizeof g, pulled == 1 ? T("1 subrayado de tu otro lector") : T("%d subrayados de tus otros lectores"), pulled);
        snprintf(out, n, "%s%s%s%s%s%s%s", a, up && down ? " · " : "", b, (up || down) && marks ? " · " : "", h,
                 (up || down || marks) && pulled ? " · " : "", g);
    }
    else if (code == 401) snprintf(out, n, "%s", T("El servidor no acepta tu usuario o contraseña. Vuelve a ponerlos en pockit.yous.dev."));
    else if (code < 0) snprintf(out, n, "%s", T("No hay conexión con el servidor de tus lectores."));
    else snprintf(out, n, T("El servidor de tus lectores respondió con un error (%d)."), code);
    ks_note(out);
    return ok;
}
