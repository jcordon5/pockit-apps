/* Prueba en el Mac de los catálogos OPDS: lee un catálogo de verdad, busca y baja un libro.
 *   cc -I. -DFLASHDIR='"/tmp/pk-opds"' tests/opds_test.c -o /tmp/ot && /tmp/ot [dirección]
 * Sin dirección, Project Gutenberg en español. */
#define OPDS_TEST
#include <stdio.h>
const char *T(const char *s) { return s; }
#include "../apps/pockit/opds.c"

static void show(const OpdsFeed *f, int max)
{
    printf("«%s» · %d entradas · siguiente: %s · buscar: %s%s\n", f->title, f->n, f->next[0] ? "sí" : "no", f->search, f->search_is_template ? " (plantilla)" : "");
    for (int i = 0; i < f->n && i < max; i++)
        printf("  %s %-40.40s | %-24.24s | %s\n", f->e[i].download[0] ? "📖" : f->e[i].pub ? "📕" : "📁", f->e[i].title, f->e[i].author, f->e[i].download[0] ? f->e[i].download : f->e[i].nav);
}

int main(int argc, char **argv)
{
    char err[300], url[1300];
    OpdsCatalog c = { .name = "Gutenberg en español", .url = "https://www.gutenberg.org/ebooks/search.opds/?query=l.es", .search = "https://www.gutenberg.org/ebooks/search.opds/?query=l.es+{searchTerms}" };
    if (argc > 1) snprintf(c.url, sizeof c.url, "%s", argv[1]), c.search[0] = 0;
    if (argc > 3) snprintf(c.user, sizeof c.user, "%s", argv[2]), snprintf(c.pass, sizeof c.pass, "%s", argv[3]), snprintf(c.name, sizeof c.name, "CrossPoint Sync");
    OpdsFeed f = { 0 };
    if (!opds_fetch(&c, c.url, &f, err, sizeof err)) { printf("mal: %s\n", err); return 1; }
    show(&f, 6);
    if (f.next[0]) { char nx[1300]; snprintf(nx, sizeof nx, "%s", f.next); int before = f.n; opds_fetch(&c, nx, &f, err, sizeof err); printf("página siguiente: +%d\n", f.n - before); }
    /* una entrada que lleva a su página: la página del libro */
    for (int i = 0; i < f.n; i++) if (!f.e[i].download[0] && f.e[i].pub) {
        OpdsFeed b = { 0 };
        if (opds_fetch(&c, f.e[i].nav, &b, err, sizeof err)) { show(&b, 3); }
        for (int k = opds_best(&b, f.e[i].title); k >= 0; k = -1) {
            char cov[400], path[1300];
            printf("portada: %s → %s\n", b.e[k].cover, opds_cover(&c, b.e[k].cover, cov, sizeof cov) ? cov : "no");
            if (opds_download(&c, &b.e[k], path, sizeof path, err, sizeof err)) { struct stat sb; stat(path, &sb); printf("bajado: %s (%ld KB)\n", path, (long)sb.st_size / 1024); }
            else printf("no bajó: %s\n", err);
            break;
        }
        opds_free(&b);
        break;
    }
    if (opds_search_url(&c, &f, "quijote", url, sizeof url)) {
        printf("búsqueda: %s\n", url);
        OpdsFeed s = { 0 };
        if (opds_fetch(&c, url, &s, err, sizeof err)) show(&s, 3); else printf("búsqueda mal: %s\n", err);
        opds_free(&s);
    }
    opds_free(&f);
    return 0;
}
