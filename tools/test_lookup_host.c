/* Host-side check for the kernel's binary-search glyph lookup and the
 * generated table invariants. Build with clang and run on the PC. */
#include <stdio.h>
#include <string.h>
#include "cjk_font.h"
#include "pinyin_map.h"

static int cjk_cmp(const struct cjk_glyph *g, const char *buf, size_t len) {
    size_t gl = g->utf8_len;
    size_t n = gl < len ? gl : len;
    for (size_t i = 0; i < n; i++) {
        int d = (int)g->utf8[i] - (int)(unsigned char)buf[i];
        if (d) return d;
    }
    if (gl == len) return 0;
    return (gl < len) ? -1 : 1;
}

static const struct cjk_glyph *cjk_lookup(const char *buf, size_t len) {
    size_t lo = 0, hi = CJK_GLYPH_COUNT;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = cjk_cmp(&cjk_glyphs[mid], buf, len);
        if (c == 0) return &cjk_glyphs[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static int check_sorted(void) {
    for (size_t i = 1; i < CJK_GLYPH_COUNT; i++)
        if (cjk_cmp(&cjk_glyphs[i - 1], (const char *)cjk_glyphs[i].utf8,
                    cjk_glyphs[i].utf8_len) >= 0) {
            printf("SORT FAIL at %zu\n", i);
            return 0;
        }
    return 1;
}

int main(void) {
    const char *present[] = { "你", "好", "中", "文", "编", "烦", "窗", "帘", "，", "。" };
    /* ASCII is drawn from font8x16 before cjk_lookup is ever consulted. */
    const char *absent[] = { "齉", "彧", "龘", "A" };
    int ok = 1;

    printf("glyphs=%d pinyin=%d\n", CJK_GLYPH_COUNT, PINYIN_ENTRY_COUNT);
    printf("sorted=%d\n", check_sorted());

    for (size_t i = 0; i < sizeof(present) / sizeof(present[0]); i++) {
        size_t n = strlen(present[i]);
        const struct cjk_glyph *g = cjk_lookup(present[i], n);
        int found = g && g->utf8_len == n && !memcmp(g->utf8, present[i], n);
        printf("  %s -> %s\n", present[i], found ? "ok" : "MISSING");
        if (!found) ok = 0;
    }
    for (size_t i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
        size_t n = strlen(absent[i]);
        const struct cjk_glyph *g = cjk_lookup(absent[i], n);
        printf("  %s -> %s (expect absent)\n", absent[i], g ? "PRESENT" : "absent");
        if (g) ok = 0;
    }

    /* spot-check that expanded characters carry a pinyin reading */
    const char *probe[] = { "bian", "fan", "chuang" };
    for (size_t p = 0; p < sizeof(probe) / sizeof(probe[0]); p++) {
        int hits = 0;
        for (int i = 0; i < PINYIN_ENTRY_COUNT; i++)
            if (!strcmp(pinyin_table[i].pinyin, probe[p])) hits++;
        printf("  pinyin %s -> %d entries\n", probe[p], hits);
        if (!hits) ok = 0;
    }

    printf("RESULT=%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
