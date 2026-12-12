/* Prueba en el Mac del traductor de posiciones: cc -I. tests/posicion_test.c -o /tmp/pt && /tmp/pt libro.epub posición */
#define FLASHDIR "/tmp"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../common/stb_image.h"
#include "../common/posicion.h"

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "uso: %s libro.epub posición...\n", argv[0]); return 2; }
    int fails = 0;
    for (int i = 2; i < argc; i++) {
        char a[600], b[600];
        const char *in = argv[i];
        int cfi = strstr(in, "epubcfi") != NULL;
        int r = cfi ? po_cfi_to_xpath(argv[1], in, a, sizeof a) : po_xpath_to_cfi(argv[1], in, a, sizeof a);
        int r2 = r ? -1 : (cfi ? po_xpath_to_cfi(argv[1], a, b, sizeof b) : po_cfi_to_xpath(argv[1], a, b, sizeof b));
        printf("%s\n  → %s\n  ← %s\n", in, r ? "(error)" : a, r2 ? "(error)" : b);
        if (r || r2) fails++;
    }
    return fails != 0;
}
