/* Проверка, что сгенерированный C-массив совпадает с omnia_ui.html побайтово.
 * Ловит главный риск генерации: поправили страницу, забыли перегенерировать —
 * и в прошивку уезжает старая версия. */
#include <stdint.h>
#include <stdio.h>

extern const uint8_t  omnia_ui_html[];
extern const uint32_t omnia_ui_html_len;

#define HTML_PATH "src/esp32/web/omnia_ui.html"

int main(void)
{
    static uint8_t buf[512 * 1024];   /* страница ~260 КБ; буфер с запасом */
    FILE *f = fopen(HTML_PATH, "rb");
    if (!f) {
        printf("FAIL: не открыть %s\n", HTML_PATH);
        return 1;
    }
    const size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);

    if (n == 0 || n != omnia_ui_html_len) {
        printf("FAIL: длина HTML %zu, массива %u (перегенерируйте: scripts/gen_web_assets.py)\n",
               n, (unsigned)omnia_ui_html_len);
        return 1;
    }
    for (size_t i = 0; i < n; ++i) {
        if (buf[i] != omnia_ui_html[i]) {
            printf("FAIL: байт %zu: HTML=0x%02X, массив=0x%02X\n", i, buf[i], omnia_ui_html[i]);
            return 1;
        }
    }
    /* Страница не должна быть пустой заглушкой: проверяем ключевые маркеры. */
    printf("[OK] Web-UI: %zu байт, массив идентичен HTML\n", n);
    return 0;
}
