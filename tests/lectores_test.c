/* Prueba en el Mac de la sincronización con tus otros lectores, contra copias de las bases de datos:
 *   cc -I. -DFLASHDIR='"/ruta/a/la/copia"' tests/lectores_test.c -o /tmp/lt && /tmp/lt */
#define KOSYNC_TEST
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../common/stb_image.h"
#include "../apps/pockit/lectores.c"

int main(void)
{
    char out[400];
    int ok = lectores_sync(out, sizeof out);
    printf("%s · %s\n", ok ? "bien" : "mal", out);
    return !ok;
}
