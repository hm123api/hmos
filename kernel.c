/* HMOS Limine-protocol x86_64 kernel (shared BIOS + UEFI Limine chainload).
 * Higher-half, freestanding C. Draws 8x16 ASCII and 16x16 CJK to the
 * framebuffer. UTF-8 codepoint line model plus a built-in mini pinyin IME.
 */
#include <stdint.h>
#include <stddef.h>
#include "limine.h"
#include "font.h"
#include "cjk_font.h"
#include "pinyin_map.h"

/* ---- Limine requests (must live in .limine_requests, kept by linker) ---- */

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_firmware_type_request firmware_type_request = {
    .id = LIMINE_FIRMWARE_TYPE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_tsc_frequency_request tsc_frequency_request = {
    .id = LIMINE_TSC_FREQUENCY_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

/* ---- screen geometry ----
 * ASCII glyphs are 8x16; CJK glyphs are 16x16 and occupy two ASCII columns.
 * An ASCII column cell is 8 px wide; CJK spans two such cells. */

#define CELL_W   FONT_W
#define CELL_H   FONT_H
#define CELL_XSP 1
#define CELL_YSP 1
#define STRIDE_X (CELL_W + CELL_XSP)
#define STRIDE_Y (CELL_H + CELL_YSP)

#define MAX_LINE 256   /* UTF-8 byte capacity of the input line */

/* ---- PS/2 keyboard scan codes ---- */

#define KBD_DATA   0x60
#define KBD_STATUS 0x64

#define SCAN_ESC       0x01
#define SCAN_BACKSPACE 0x0e
#define SCAN_TAB       0x0f
#define SCAN_ENTER     0x1c
#define SCAN_SPACE     0x39
#define SCAN_LSHIFT    0x2a
#define SCAN_RSHIFT    0x36
#define SCAN_CAPS      0x3a
#define SCAN_LEFT      0x4b
#define SCAN_RIGHT     0x4d
#define SCAN_DEL       0x53
#define SCAN_EXT_PREFIX 0xe0

/* ---- kernel state ---- */

static struct limine_framebuffer *g_fb = 0;
static size_t g_cols;
static size_t g_rows;

static char   g_line[MAX_LINE];
static size_t g_len;      /* bytes currently in the line */
static size_t g_cursor;   /* insertion index, 0..g_len  */

static size_t g_cur_row;  /* row where the input prompt lives */
static int    g_shift;
static int    g_caps;
static int    g_ext;      /* next make-code follows an E0 extended prefix */

/* ---- mini pinyin IME state ---- */
#define IME_MAX_CAND 8
#define IME_PY_LEN   32

static int    g_ime_on;                 /* 1 = pinyin candidate mode */
static char   g_pinyin[IME_PY_LEN];     /* pinyin letters being typed */
static size_t g_py_len;
static char   g_cands[IME_MAX_CAND][4]; /* candidate hanzi (UTF-8) */
static size_t g_cand_n;                 /* candidates matched so far */

static uint64_t g_tsc_freq = 0;   /* TSC ticks per second, 0 if unavailable */

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* ---- helpers ---- */

static void hcf(void) { for (;;) { __asm__ volatile ("hlt"); } }

static size_t xstrlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

static int xstrcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int xstrncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

/* Number of UTF-8 bytes that make up the code point starting at b[0].
 * Returns 1 for an ASCII lead byte; 0 if the lead byte is invalid. */
static int utf8_seq_len(uint8_t b) {
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 0;
}

/* Decode one UTF-8 code point from buf[0..max], write its byte length to
 * *seq, return the code point (0 on malformed input). */
static uint32_t utf8_decode(const char *buf, size_t max, int *seq) {
    if (max == 0) { *seq = 0; return 0; }
    uint8_t b0 = (uint8_t)buf[0];
    int n = utf8_seq_len(b0);
    if (n == 0 || (size_t)n > max) { *seq = 1; return 0; }
    uint32_t cp;
    if (n == 1) { cp = b0; }
    else if (n == 2) { cp = (b0 & 0x1F) << 6 | ((uint8_t)buf[1] & 0x3F); }
    else if (n == 3) { cp = (b0 & 0x0F) << 12 | ((uint8_t)buf[1] & 0x3F) << 6 | ((uint8_t)buf[2] & 0x3F); }
    else { cp = (b0 & 0x07) << 18 | ((uint8_t)buf[1] & 0x3F) << 12 | ((uint8_t)buf[2] & 0x3F) << 6 | ((uint8_t)buf[3] & 0x3F); }
    *seq = n;
    return cp;
}

/* Lexicographic compare of a table entry against a UTF-8 byte sequence.
 * Both use plain byte order, which is exactly how cjk_font.h is sorted. */
static int cjk_cmp(const struct cjk_glyph *g, const char *buf, size_t len) {
    size_t gl = g->utf8_len;
    size_t n = gl < len ? gl : len;
    for (size_t i = 0; i < n; i++) {
        int d = (int)g->utf8[i] - (int)(uint8_t)buf[i];
        if (d) return d;
    }
    if (gl == len) return 0;
    return (gl < len) ? -1 : 1;
}

/* Look up a CJK glyph for the UTF-8 sequence at buf[0..len-1]. Returns the
 * glyph pointer, or NULL if it is not bundled. The table is sorted by UTF-8
 * bytes (see cjk_font.h), so this is a binary search. */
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

/* Number of ASCII columns occupied by the code points in buf[0..len-1]. */
static size_t line_width(const char *buf, size_t len) {
    size_t cols = 0, i = 0;
    while (i < len) {
        int seq;
        uint32_t cp = utf8_decode(buf + i, len - i, &seq);
        if (seq <= 0) seq = 1;
        cols += (cp < 0x80) ? 1 : 2;
        i += (size_t)seq;
    }
    return cols;
}

static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void io_wait(void) {
    /* Short delay to let the 8042 catch up between port accesses. */
    __asm__ volatile ("outb %%al, $0x80" : : "a"(0));
}

/* ---- glyph / text drawing ---- */

static void put_glyph(struct limine_framebuffer *fb, const uint8_t *glyph,
                      size_t x, size_t y, uint32_t fg) {
    volatile uint32_t *base = fb->address;
    for (size_t row = 0; row < FONT_H; row++) {
        uint8_t bits = glyph[row];
        for (size_t col = 0; col < FONT_W; col++) {
            if (bits & (0x80 >> col)) {
                size_t px = x + col;
                size_t py = y + row;
                if (px < fb->width && py < fb->height) {
                    base[py * (fb->pitch / 4) + px] = fg;
                }
            }
        }
    }
}

static void draw_char_at(struct limine_framebuffer *fb, char c, size_t col, size_t row, uint32_t fg) {
    unsigned char idx = (unsigned char)c;
    put_glyph(fb, font8x16[idx], col * STRIDE_X, row * STRIDE_Y, fg);
}

static void put_cjk(struct limine_framebuffer *fb, const uint8_t *bitmap,
                    size_t x, size_t y, uint32_t fg) {
    volatile uint32_t *base = fb->address;
    for (size_t row = 0; row < CJK_GLYPH_H; row++) {
        uint16_t bits = ((uint16_t)bitmap[row * 2] << 8) | bitmap[row * 2 + 1];
        for (size_t col = 0; col < CJK_GLYPH_W; col++) {
            if (bits & (0x8000 >> col)) {
                size_t px = x + col;
                size_t py = y + row;
                if (px < fb->width && py < fb->height) {
                    base[py * (fb->pitch / 4) + px] = fg;
                }
            }
        }
    }
}

/* Draw one UTF-8 code point at screen column `col` (ASCII-column units).
 * Returns the number of ASCII columns the glyph occupies (1 ASCII, 2 CJK). */
static size_t draw_codepoint_at(const char *buf, size_t len, size_t col,
                               size_t row, uint32_t fg) {
    int seq;
    uint32_t cp = utf8_decode(buf, len, &seq);
    if (seq == 0) seq = 1;

    if (cp < 0x80) {
        draw_char_at(g_fb, (char)cp, col, row, fg);
        return 1;
    }

    const struct cjk_glyph *g = cjk_lookup(buf, (size_t)seq);
    size_t px0 = col * STRIDE_X;
    size_t py0 = row * STRIDE_Y;
    if (g) {
        put_cjk(g_fb, g->bitmap, px0, py0, fg);
    } else {
        /* missing glyph: hollow box spanning two columns */
        volatile uint32_t *base = g_fb->address;
        for (size_t r = 0; r < CJK_GLYPH_H; r++) {
            for (size_t c = 0; c < CJK_GLYPH_W; c++) {
                if (r == 0 || r == CJK_GLYPH_H - 1 || c == 0 || c == CJK_GLYPH_W - 1) {
                    size_t px = px0 + c, py = py0 + r;
                    if (px < g_fb->width && py < g_fb->height)
                        base[py * (g_fb->pitch / 4) + px] = fg;
                }
            }
        }
    }
    return 2;
}

/* Render one UTF-8 line (no null terminator required) at a screen row.
 * `start_col` is the ASCII-column unit the first glyph occupies. */
static void draw_line_at(const char *buf, size_t len, size_t row, uint32_t fg, size_t start_col) {
    size_t col = start_col;
    size_t i = 0;
    while (i < len) {
        int seq;
        utf8_decode(buf + i, len - i, &seq);
        if (seq <= 0) seq = 1;
        col += draw_codepoint_at(buf + i, len - i, col, row, fg);
        i += (size_t)seq;
    }
}

static void fb_clear(struct limine_framebuffer *fb, uint32_t color) {
    volatile uint32_t *base = fb->address;
    size_t count = (fb->pitch / 4) * fb->height;
    for (size_t i = 0; i < count; i++) base[i] = color;
}

/* Clear one text row across the full pixel band. A per-cell erase leaves the
 * 1 px inter-cell gaps untouched, which shows up as vertical stripes behind
 * 16 px CJK glyphs; clearing the band avoids that. */
static void clear_text_row(size_t row) {
    volatile uint32_t *base = g_fb->address;
    size_t pitch = g_fb->pitch / 4;
    size_t y0 = row * STRIDE_Y;
    for (size_t y = 0; y < STRIDE_Y; y++) {
        size_t py = y0 + y;
        if (py >= g_fb->height) break;
        for (size_t x = 0; x < g_fb->width; x++) base[py * pitch + x] = 0;
    }
}

/* Erase every glyph on one screen row, then redraw the line content. */
static void redraw_input_row(void) {
    clear_text_row(g_cur_row);
    /* prompt "> " then the buffered text, text starts at column 2 */
    draw_char_at(g_fb, '>', 0, g_cur_row, 0x00CCCCCCu);
    draw_char_at(g_fb, ' ', 1, g_cur_row, 0x00CCCCCCu);
    draw_line_at(g_line, g_len, g_cur_row, 0x00FFFFFFu, 2);
}

/* Solid block cursor at the insertion cell. On: fill the cell with an
 * inverted background and draw the glyph in the opposite color; off: leave
 * the plain glyph. No cross-frame XOR, so the old cursor cell never leaves
 * residue on a character. CJK cells are two ASCII columns wide. */
static void draw_cursor(int on) {
    if (!g_fb) return;

    /* columns taken by the text already typed before the cursor */
    size_t prefix_cols = line_width(g_line, g_cursor);
    size_t col = prefix_cols + 2;  /* after "> " */
    size_t px0 = col * STRIDE_X;
    size_t py0 = g_cur_row * STRIDE_Y;
    volatile uint32_t *base = g_fb->address;

    if (!on) return;

    int seq = 0;
    uint32_t cp = (g_cursor < g_len) ? utf8_decode(g_line + g_cursor, g_len - g_cursor, &seq) : 0;
    if (seq <= 0) seq = 1;
    int is_cjk = (cp >= 0x80);
    size_t block_w = is_cjk ? CJK_GLYPH_W : CELL_W;

    /* fill block background */
    for (size_t row = 0; row < CELL_H; row++) {
        size_t py = py0 + row;
        if (py >= g_fb->height) continue;
        for (size_t dx = 0; dx < block_w; dx++) {
            size_t px = px0 + dx;
            if (px >= g_fb->width) continue;
            base[py * (g_fb->pitch / 4) + px] = 0x00FFFFFFu;
        }
    }

    /* glyph on top, in dark color so it reads as inverted */
    if (g_cursor < g_len) {
        if (is_cjk) {
            const struct cjk_glyph *g = cjk_lookup(g_line + g_cursor, (size_t)seq);
            if (g) {
                for (size_t row = 0; row < CJK_GLYPH_H; row++) {
                    uint16_t bits = ((uint16_t)g->bitmap[row * 2] << 8) | g->bitmap[row * 2 + 1];
                    size_t py = py0 + row;
                    if (py >= g_fb->height) continue;
                    for (size_t c = 0; c < CJK_GLYPH_W; c++) {
                        if (bits & (0x8000 >> c)) {
                            size_t px = px0 + c;
                            if (px < g_fb->width) base[py * (g_fb->pitch / 4) + px] = 0x00000000u;
                        }
                    }
                }
            }
        } else {
            unsigned char idx = (unsigned char)cp;
            const uint8_t *glyph = font8x16[idx];
            for (size_t row = 0; row < FONT_H; row++) {
                uint8_t bits = glyph[row];
                size_t py = py0 + row;
                if (py >= g_fb->height) continue;
                for (size_t c = 0; c < FONT_W; c++) {
                    if (bits & (0x80 >> c)) {
                        size_t px = px0 + c;
                        if (px < g_fb->width) base[py * (g_fb->pitch / 4) + px] = 0x00000000u;
                    }
                }
            }
        }
    }
}

/* Redraw the input row and restore the cursor at the current position. */
static void refresh_input(int cursor_on) {
    redraw_input_row();
    draw_cursor(cursor_on);
}

/* Move all rows up by one, clear the bottom row. Simple single-screen paging. */
static void scroll_up(void) {
    volatile uint32_t *base = g_fb->address;
    size_t line_bytes = STRIDE_Y;
    size_t dst_pitch = g_fb->pitch / 4;
    for (size_t row = 1; row < g_rows; row++) {
        for (size_t y = 0; y < STRIDE_Y; y++) {
            size_t src = (row * STRIDE_Y + y) * dst_pitch;
            size_t dst = ((row - 1) * STRIDE_Y + y) * dst_pitch;
            for (size_t x = 0; x < g_fb->width; x++) base[dst + x] = base[src + x];
        }
    }
    /* clear bottom row */
    for (size_t y = 0; y < line_bytes && (g_rows - 1) * STRIDE_Y + y < g_fb->height; y++) {
        size_t py = (g_rows - 1) * STRIDE_Y + y;
        for (size_t x = 0; x < g_fb->width; x++) base[py * dst_pitch + x] = 0;
    }
}

/* Write a message on a fresh new line; scroll if the prompt row hits the bottom. */
static void print_line(const char *msg, uint32_t fg) {
    if (g_cur_row + 1 >= g_rows) {
        scroll_up();
        g_cur_row = g_rows - 1;
    } else {
        g_cur_row++;
    }
    size_t len = xstrlen(msg);
    if (len > g_cols) len = g_cols;
    draw_line_at(msg, len, g_cur_row, fg, 0);
}

/* ---- keyboard ---- */

/* Standard XT set-1 scancode to ASCII, shift-aware. Returns 0 for non-printable. */
static char scan_to_ascii(uint8_t code, int shift) {
    /* plain / shifted pairs */
    static const char lower[] = {
        0,  0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
        'q','w','e','r','t','y','u','i','o','p','[',']','\\', 0,
        'a','s','d','f','g','h','j','k','l',';','\'','`',
        0, '\\','z','x','c','v','b','n','m',',','.','/'
    };
    static const char upper[] = {
        0,  0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0,
        'Q','W','E','R','T','Y','U','I','O','P','{','}','|', 0,
        'A','S','D','F','G','H','J','K','L',':','"','~',
        0, '|','Z','X','C','V','B','N','M','<','>','?'
    };
    if (code >= sizeof(lower)) return 0;
    return shift ? upper[code] : lower[code];
}

static int kbd_has_data(void) {
    return (inb(KBD_STATUS) & 0x01) != 0;
}

/* Drain any leftover bytes the firmware/bootloader left in the 8042 output
 * buffer, so stale scan codes are not mistaken for fresh input. */
static void kbd_flush(void) {
    while (kbd_has_data()) {
        (void)inb(KBD_DATA);
        io_wait();
    }
}

/* Place a printable char into the line buffer at the cursor index. */
static void line_insert(char c) {
    if (g_len >= MAX_LINE - 1) return;
    /* shift the tail right */
    for (size_t i = g_len; i > g_cursor; i--) g_line[i] = g_line[i - 1];
    g_line[g_cursor] = c;
    g_len++;
    g_cursor++;
}

/* Byte offset of the code point immediately before the cursor, or 0 when at
 * the start. Used by backspace to remove a whole UTF-8 sequence. */
static size_t prev_seq_start(void) {
    if (g_cursor == 0) return 0;
    size_t i = g_cursor;
    /* walk back over continuation bytes (10xxxxxx) */
    while (i > 0 && ((uint8_t)g_line[i - 1] & 0xC0) == 0x80) i--;
    if (i > 0) i--;  /* lead byte */
    return i;
}

/* Byte offset of the code point after the one under the cursor. */
static size_t next_seq_start(void) {
    int seq;
    utf8_decode(g_line + g_cursor, g_len - g_cursor, &seq);
    if (seq <= 0) seq = 1;
    return g_cursor + (size_t)seq;
}

static void line_backspace(void) {
    if (g_cursor == 0) return;
    size_t start = prev_seq_start();
    size_t n = g_cursor - start;
    for (size_t i = start; i < g_len - n; i++) g_line[i] = g_line[i + n];
    g_len -= n;
    g_cursor = start;
    g_line[g_len] = 0;
}

static void line_del_at_cursor(void) {
    if (g_cursor >= g_len) return;
    size_t next = next_seq_start();
    size_t n = next - g_cursor;
    for (size_t i = g_cursor; i < g_len - n; i++) g_line[i] = g_line[i + n];
    g_len -= n;
    g_line[g_len] = 0;
}

/* Insert a UTF-8 byte sequence into the line at the cursor. */
static void line_insert_utf8(const char *s, size_t n) {
    if (g_len + n > MAX_LINE - 1) return;
    for (size_t i = 0; i < n; i++) {
        for (size_t j = g_len; j > g_cursor; j--) g_line[j] = g_line[j - 1];
        g_line[g_cursor] = s[i];
        g_len++;
        g_cursor++;
    }
}

static void ime_reset(void) {
    g_py_len = 0;
    g_pinyin[0] = 0;
    g_cand_n = 0;
}

/* Collect up to IME_MAX_CAND hanzi whose pinyin matches the buffer.
 * Exact pinyin wins; a prefix match fills any leftover slots. */
static void refresh_candidates(void) {
    g_cand_n = 0;
    if (g_py_len == 0) return;

    /* exact pinyin match first */
    for (size_t i = 0; i < PINYIN_ENTRY_COUNT && g_cand_n < IME_MAX_CAND; i++) {
        const char *py = pinyin_table[i].pinyin;
        if (xstrlen(py) == g_py_len && xstrcmp(py, g_pinyin) == 0) {
            const char *hz = pinyin_table[i].hanzi;
            size_t n = xstrlen(hz); if (n > 3) n = 3;
            size_t k;
            for (k = 0; k < g_cand_n; k++) if (xstrcmp(g_cands[k], hz) == 0) break;
            if (k == g_cand_n) {
                for (size_t b = 0; b < n; b++) g_cands[g_cand_n][b] = hz[b];
                g_cands[g_cand_n][n] = 0;
                g_cand_n++;
            }
        }
    }
    /* prefix match fills the rest */
    for (size_t i = 0; i < PINYIN_ENTRY_COUNT && g_cand_n < IME_MAX_CAND; i++) {
        const char *py = pinyin_table[i].pinyin;
        if (xstrncmp(py, g_pinyin, g_py_len) == 0) {
            const char *hz = pinyin_table[i].hanzi;
            size_t k;
            for (k = 0; k < g_cand_n; k++) if (xstrcmp(g_cands[k], hz) == 0) break;
            if (k == g_cand_n) {
                size_t n = xstrlen(hz); if (n > 3) n = 3;
                for (size_t b = 0; b < n; b++) g_cands[g_cand_n][b] = hz[b];
                g_cands[g_cand_n][n] = 0;
                g_cand_n++;
            }
        }
    }
}

/* The candidate bar always sits directly under the input prompt. Derive it
 * from g_cur_row instead of caching it: the prompt moves down on every submit,
 * and a cached row would leave the bar stranded on an older line. */
static size_t cand_row(void) { return g_cur_row + 1; }

/* Erase the candidate bar row, if it is on screen. */
static void erase_cand_row(void) {
    size_t row = cand_row();
    if (row >= g_rows) return;
    clear_text_row(row);
}

/* Keep one spare row under the prompt while the IME is active: if the prompt
 * sits on the last row, scroll so the bar still fits below it. */
static void ensure_cand_room(void) {
    if (g_cur_row + 1 < g_rows) return;
    scroll_up();
    g_cur_row = g_rows - 2;   /* leaves the last row free for the bar */
    redraw_input_row();
}

/* Draw the candidate bar under the input row: 拼音  1.你 2.好 ... */
static void draw_candidates(void) {
    erase_cand_row();
    if (!g_ime_on) return;
    size_t row = cand_row();
    if (row >= g_rows) return;
    size_t col = 0;
    for (size_t i = 0; i < g_py_len; i++) {
        draw_char_at(g_fb, g_pinyin[i], col, row, 0x0088CCFFu);
        col++;
    }
    for (size_t i = 0; i < g_cand_n; i++) {
        col++;  /* gap between candidates */
        draw_char_at(g_fb, (char)('1' + (int)i), col, row, 0x00CCCCCCu); col++;
        draw_char_at(g_fb, '.', col, row, 0x00CCCCCCu); col++;
        col += draw_codepoint_at(g_cands[i], xstrlen(g_cands[i]), col, row, 0x00FFFFFFu);
    }
}

/* Pick candidate idx, insert its hanzi, then clear the pinyin buffer. */
static void ime_pick(size_t idx) {
    if (idx >= g_cand_n) return;
    line_insert_utf8(g_cands[idx], xstrlen(g_cands[idx]));
    ime_reset();
}

/* Command placeholder: report the submitted line. Real dispatch hooks go here.
 * The prompt line itself stays on screen as the record of what was typed, so
 * only the reply is printed below it. */
static void run_command(void) {
    g_line[g_len] = 0;

    if (g_len == 0) {
        print_line("（空命令）", 0x00888888u);
    } else {
        print_line("HMOS：已收到命令。", 0x00FFFFFFu);
    }

    /* reset buffer for the next entry */
    g_len = 0;
    g_cursor = 0;
    g_line[0] = 0;
    ime_reset();

    /* The echo and reply already occupy the current rows; park the next input
     * prompt on a fresh row so redrawing the empty input line cannot erase the
     * reply just printed. At the bottom of the screen the reply was drawn on
     * the last row, so scroll it up first instead of reusing that row. */
    if (g_cur_row + 1 >= g_rows) {
        scroll_up();
        g_cur_row = g_rows - 1;
    } else {
        g_cur_row++;
    }
}

/* Drain one scancode from the data port and update the line. */
static void kbd_poll(int cursor_on) {
    while (kbd_has_data()) {
        uint8_t code = inb(KBD_DATA);
        io_wait();

        /* Extended prefix (E0) marks arrow keys / Del etc. */
        if (code == SCAN_EXT_PREFIX) { g_ext = 1; continue; }

        int release = code & 0x80;
        uint8_t make = code & 0x7f;

        if (release) {
            /* key release: 0x80 | make-code. Track shift release. */
            if (make == SCAN_LSHIFT || make == SCAN_RSHIFT) g_shift = 0;
            g_ext = 0;
            continue;
        }

        switch (make) {
            case SCAN_LSHIFT:
            case SCAN_RSHIFT:
                g_shift = 1;
                break;
            case SCAN_CAPS:
                g_caps = !g_caps;
                break;
            case SCAN_TAB:
                /* Toggle pinyin IME / direct ASCII input. */
                g_ime_on = !g_ime_on;
                ime_reset();
                if (g_ime_on) ensure_cand_room();
                redraw_input_row();
                draw_candidates();
                break;
            case SCAN_ESC:
                if (g_ime_on) { ime_reset(); draw_candidates(); }
                break;
            case SCAN_SPACE:
                if (g_ime_on) {
                    ime_pick(0);
                    refresh_input(cursor_on);
                    draw_candidates();
                }
                break;
            case SCAN_ENTER:
                /* Clear any pending candidate bar before the committed output,
                 * so it never erases the echo/reply lines drawn afterwards. */
                erase_cand_row();
                ime_reset();
                redraw_input_row();
                run_command();
                refresh_input(1);
                break;
            case SCAN_BACKSPACE:
                if (g_ime_on && g_py_len > 0) {
                    g_py_len--;
                    g_pinyin[g_py_len] = 0;
                    refresh_candidates();
                    draw_candidates();
                } else {
                    line_backspace();
                    refresh_input(cursor_on);
                }
                break;
            case SCAN_LEFT:
                if (g_ext && g_cursor > 0) { g_cursor = prev_seq_start(); refresh_input(cursor_on); }
                break;
            case SCAN_RIGHT:
                if (g_ext && g_cursor < g_len) { g_cursor = next_seq_start(); refresh_input(cursor_on); }
                break;
            case SCAN_DEL:
                if (g_ext) { line_del_at_cursor(); refresh_input(cursor_on); }
                break;
            default: {
                int eff_shift = g_shift ^ g_caps;
                char c = scan_to_ascii(make, eff_shift);
                if (!c) break;
                if (g_ime_on) {
                    if (c >= 'a' && c <= 'z') {
                        if (g_py_len < IME_PY_LEN - 1) {
                            g_pinyin[g_py_len++] = c;
                            g_pinyin[g_py_len] = 0;
                            refresh_candidates();
                            ensure_cand_room();
                            draw_candidates();
                        }
                    } else if (c >= '1' && c <= '8') {
                        ime_pick((size_t)(c - '1'));
                        refresh_input(cursor_on);
                        ensure_cand_room();
                        draw_candidates();
                    } else if (c == ' ') {
                        ime_pick(0);
                        refresh_input(cursor_on);
                        ensure_cand_room();
                        draw_candidates();
                    }
                } else {
                    line_insert(c);
                    refresh_input(cursor_on);
                }
                break;
            }
        }
        g_ext = 0;
    }
}

/* ---- main ---- */

void kmain(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) hcf();
    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count < 1) hcf();

    struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
    if (fb->memory_model != LIMINE_FRAMEBUFFER_RGB || fb->bpp != 32) hcf();

    g_fb = fb;
    fb_clear(fb, 0x00000000u);

    g_cols = fb->width  / STRIDE_X;
    g_rows = fb->height / STRIDE_Y;
    if (g_cols < 8) g_cols = 8;
    if (g_rows < 4) g_rows = 4;

    g_len = 0; g_cursor = 0; g_line[0] = 0;
    g_shift = 0; g_caps = 0; g_ext = 0;
    g_ime_on = 0;
    ime_reset();
    g_cur_row = 2;

    if (tsc_frequency_request.response) {
        g_tsc_freq = tsc_frequency_request.response->frequency;
    }

    __asm__ volatile ("sti");
    kbd_flush();

    /* welcome banner on row 0, Chinese sample on row 1, prompt on row 2 */
    draw_line_at("HMOS 命令行：输入文字后回车，按 Tab 切换中文。",
                 xstrlen("HMOS 命令行：输入文字后回车，按 Tab 切换中文。"),
                 0, 0x0088CCFFu, 0);
    draw_line_at("你好，中文操作系统",
                 xstrlen("你好，中文操作系统"),
                 1, 0x00FFFFFFu, 0);
    refresh_input(1);

    /* Blink every 500 ms using the TSC; fall back to a counter if the
     * frequency request was not provided by the bootloader. */
    const uint64_t BLINK_TICKS = g_tsc_freq ? g_tsc_freq / 2 : 0;
    uint64_t last_ts = g_tsc_freq ? rdtsc() : 0;
    uint64_t blink = 0;
    int cursor_on = 1;

    for (;;) {
        kbd_poll(cursor_on);

        if (g_tsc_freq) {
            uint64_t now = rdtsc();
            if (now - last_ts >= BLINK_TICKS) {
                last_ts = now;
                cursor_on = !cursor_on;
                refresh_input(cursor_on);
            }
        } else {
            blink++;
            if ((blink & 0x7f) == 0) {
                cursor_on = !cursor_on;
                refresh_input(cursor_on);
            }
        }
        /* Tight polling: do not hlt, so scan codes are picked up promptly. */
    }
}
