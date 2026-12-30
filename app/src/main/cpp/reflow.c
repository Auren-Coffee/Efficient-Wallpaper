/* reflow: PDF -> EPUB-grade responsive single-file HTML ebook (MuPDF C engine)
 *
 * Build:
 *   gcc -O2 -Wall -Wextra reflow.c -lmupdf -lm -o reflow
 *
 * Usage:
 *   reflow in.pdf out.html [options]
 *
 * Options:
 *   --hide-figures       Hide images/tables behind tap-to-reveal buttons
 *   --scan               Force OCR/scanned-PDF heuristics
 *   --no-scan            Disable OCR/scanned-PDF heuristics
 *   --keep-headers       Do not strip repeated running headers/footers
 *   --title TEXT         Override document title
 *   --max-img-width PX   Cap rendered figure width in pixels (default: 1200)
 *   --pages A-B          Convert only 1-based page range A through B
 */

#include <mupdf/fitz.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Dynamic String Buffer (overflow-safe)
 * ========================================================================= */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}

static void sb_clear(StrBuf *sb) {
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return;
    size_t ncap = sb->cap ? sb->cap * 2 : 128;
    while (ncap < need) ncap *= 2;
    char *p = realloc(sb->data, ncap);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    sb->data = p;
    sb->cap  = ncap;
}

static void sb_append_len(StrBuf *sb, const char *s, size_t n) {
    if (!n) return;
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append_str(StrBuf *sb, const char *s) {
    if (s) sb_append_len(sb, s, strlen(s));
}

static void sb_append_char(StrBuf *sb, char c) {
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len]   = '\0';
}

static void sb_append_rune(StrBuf *sb, int c) {
    char tmp[8];
    int n = fz_runetochar(tmp, c);
    if (n > 0) sb_append_len(sb, tmp, (size_t)n);
}

static void sb_append_html_escaped_rune(StrBuf *sb, int c) {
    switch (c) {
        case '<': sb_append_str(sb, "&lt;");  break;
        case '>': sb_append_str(sb, "&gt;");  break;
        case '&': sb_append_str(sb, "&amp;"); break;
        case '"': sb_append_str(sb, "&quot;"); break;
        default:  sb_append_rune(sb, c);      break;
    }
}

static void sb_append_html_escaped_str(StrBuf *sb, const char *s) {
    while (s && *s) {
        int c = 0;
        s += fz_chartorune(&c, s);
        sb_append_html_escaped_rune(sb, c);
    }
}

static void sb_trim_end(StrBuf *sb) {
    while (sb->len > 0 && (sb->data[sb->len - 1] == ' ' || sb->data[sb->len - 1] == '\t' ||
                           sb->data[sb->len - 1] == '\r' || sb->data[sb->len - 1] == '\n')) {
        sb->data[--sb->len] = '\0';
    }
}

static void sb_collapse_ws(StrBuf *sb) {
    if (!sb->data || !sb->len) return;
    size_t w = 0;
    int prev_sp = 1;
    for (size_t r = 0; r < sb->len; r++) {
        unsigned char ch = (unsigned char)sb->data[r];
        int is_sp = (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n');
        if (is_sp) {
            if (!prev_sp) sb->data[w++] = ' ';
            prev_sp = 1;
        } else {
            sb->data[w++] = (char)ch;
            prev_sp = 0;
        }
    }
    while (w > 0 && sb->data[w - 1] == ' ') w--;
    sb->data[w] = '\0';
    sb->len = w;
}

static void sb_appendf(StrBuf *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need > 0) {
        sb_reserve(sb, (size_t)need);
        vsnprintf(sb->data + sb->len, (size_t)need + 1, fmt, ap2);
        sb->len += (size_t)need;
    }
    va_end(ap2);
}

/* Decode HTML tags into plain text (also unescaping basic entities for TOC/matching) */
static void html_to_plain(const char *src, StrBuf *dst, bool unescape_entities) {
    sb_clear(dst);
    if (!src) return;
    bool in_tag = false;
    for (const char *p = src; *p; ) {
        if (*p == '<') { in_tag = true; p++; continue; }
        if (*p == '>') { in_tag = false; p++; continue; }
        if (in_tag) { p++; continue; }
        if (unescape_entities && *p == '&') {
            if (!strncmp(p, "&lt;", 4))       { sb_append_char(dst, '<'); p += 4; continue; }
            if (!strncmp(p, "&gt;", 4))       { sb_append_char(dst, '>'); p += 4; continue; }
            if (!strncmp(p, "&amp;", 5))      { sb_append_char(dst, '&'); p += 5; continue; }
            if (!strncmp(p, "&quot;", 6))     { sb_append_char(dst, '"'); p += 6; continue; }
            if (!strncmp(p, "&#39;", 5))      { sb_append_char(dst, '\''); p += 5; continue; }
        }
        sb_append_char(dst, *p++);
    }
    sb_collapse_ws(dst);
}

/* =========================================================================
 * Options & Global State
 * ========================================================================= */
typedef struct {
    bool hide_figures;
    int  force_scan;      /* -1 = auto, 0 = false, 1 = true */
    bool keep_headers;
    const char *title_override;
    int  max_img_width;
    int  page_from;       /* 1-based inclusive, 0 = default */
    int  page_to;         /* 1-based inclusive, 0 = default */
} Config;

static Config g_cfg = {
    .hide_figures   = false,
    .force_scan     = -1,
    .keep_headers   = false,
    .title_override = NULL,
    .max_img_width  = 1200,
    .page_from      = 0,
    .page_to        = 0
};

typedef struct {
    fz_rect r;
    float   baseline;     /* baseline y coordinate */
    float   size;         /* dominant/max font size */
    float   avg_size;     /* average font size */
    int     bold;         /* 1 if all non-space glyphs are bold */
    int     italic;       /* 1 if all non-space glyphs are italic */
    int     mono;         /* 1 if all non-space glyphs are monospaced */
    int     box;          /* 1+ region index if inside callout/table */
    int     col;          /* assigned column index */
    char   *html;         /* heap-allocated inline HTML */
    char   *plain;        /* heap-allocated stripped plain text */
} Line;

typedef struct {
    Line  *items;
    size_t len, cap;
} LineVec;

static void lv_push(LineVec *v, Line item) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        Line *p = realloc(v->items, ncap * sizeof *p);
        if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
        v->items = p;
        v->cap   = ncap;
    }
    v->items[v->len++] = item;
}

static void lv_clear(LineVec *v) {
    for (size_t i = 0; i < v->len; i++) {
        free(v->items[i].html);
        free(v->items[i].plain);
    }
    v->len = 0;
}

static void lv_free(LineVec *v) {
    lv_clear(v);
    free(v->items);
    v->items = NULL;
    v->cap   = 0;
}

typedef struct {
    fz_rect *items;
    size_t len, cap;
} RectVec;

static void rv_push(RectVec *v, fz_rect r) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        fz_rect *p = realloc(v->items, ncap * sizeof *p);
        if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
        v->items = p;
        v->cap   = ncap;
    }
    v->items[v->len++] = r;
}

static void rv_clear(RectVec *v) { v->len = 0; }
static void rv_free(RectVec *v)  { free(v->items); v->items = NULL; v->len = v->cap = 0; }

typedef struct {
    fz_rect r;
    int     v_cols;       /* distinct vertical x lines */
    int     h_rows;       /* distinct horizontal y lines */
    bool    shaded;       /* true if backed by filled light rect */
    bool    is_table;     /* true if table region */
    bool    done;
    float   col_xs[64];
    int     n_col_xs;
    float   row_ys[128];
    int     n_row_ys;
} Region;

typedef struct {
    Region *items;
    size_t len, cap;
} RegionVec;

static void regv_push(RegionVec *v, Region r) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 32;
        Region *p = realloc(v->items, ncap * sizeof *p);
        if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
        v->items = p;
        v->cap   = ncap;
    }
    v->items[v->len++] = r;
}

static void regv_free(RegionVec *v) { free(v->items); v->items = NULL; v->len = v->cap = 0; }

/* Running header/footer fingerprint table */
typedef struct {
    char *key;
    int   count;
    int   last_page;
} HeaderFP;

typedef struct {
    HeaderFP *items;
    size_t len, cap;
} HeaderFPTable;

static void hfp_bump(HeaderFPTable *t, const char *key, int page) {
    if (!key || !*key) return;
    for (size_t i = 0; i < t->len; i++) {
        if (!strcmp(t->items[i].key, key)) {
            if (t->items[i].last_page != page) {
                t->items[i].count++;
                t->items[i].last_page = page;
            }
            return;
        }
    }
    if (t->len == t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 64;
        HeaderFP *p = realloc(t->items, ncap * sizeof *p);
        if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
        t->items = p;
        t->cap   = ncap;
    }
    t->items[t->len].key       = strdup(key);
    t->items[t->len].count     = 1;
    t->items[t->len].last_page = page;
    t->len++;
}

static bool hfp_is_repeated(const HeaderFPTable *t, const char *key, int threshold) {
    if (!key || !*key) return false;
    for (size_t i = 0; i < t->len; i++) {
        if (!strcmp(t->items[i].key, key))
            return t->items[i].count >= threshold;
    }
    return false;
}

static void hfp_free(HeaderFPTable *t) {
    for (size_t i = 0; i < t->len; i++) free(t->items[i].key);
    free(t->items);
    t->items = NULL;
    t->len   = t->cap = 0;
}

/* PDF Outline entries flattened for heading matching & TOC */
typedef struct {
    char *title;
    int   page;
    int   level;
} OutlineItem;

typedef struct {
    OutlineItem *items;
    size_t len, cap;
} OutlineVec;

static void ov_push(OutlineVec *v, const char *title, int page, int level) {
    if (!title || !*title) return;
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 64;
        OutlineItem *p = realloc(v->items, ncap * sizeof *p);
        if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
        v->items = p;
        v->cap   = ncap;
    }
    v->items[v->len].title = strdup(title);
    v->items[v->len].page  = page;
    v->items[v->len].level = level;
    v->len++;
}

static void ov_free(OutlineVec *v) {
    for (size_t i = 0; i < v->len; i++) free(v->items[i].title);
    free(v->items);
    v->items = NULL;
    v->len   = v->cap = 0;
}

/* Vector rules & shaded boxes collector */
static RectVec g_vlines, g_hlines, g_shades;
static FILE   *g_out = NULL;
static bool    g_scan = false;
static float   g_doc_body = 11.0f;
static float   g_doc_col_l = -1.0f;
static float   g_doc_col_r = -1.0f;
static int     g_page_count = 0;
static int     g_hf_threshold = 3;
static HeaderFPTable g_top_fp, g_bot_fp;
static OutlineVec    g_outline;
static StrBuf  g_para, g_notes;
static int     g_toc_id = 0;
static int     g_fig_count = 0;
static int     g_tbl_count = 0;
static int     g_prev_page = -1;
static int     g_prev_col = -1;
static int     g_pbox = 0;
static float   g_prev_y1 = -1e9f;
static float   g_prev_x0 = 0.0f;
static float   g_prev_x1 = 0.0f;
static float   g_prev_size = 0.0f;
static char    g_prev_plain_tail[64] = "";
static char    g_tag[16] = "p";
static int     g_list_mode = 0; /* 0=none, 1=ul, 2=ol */
static bool    g_last_was_block = true;
static char    g_doc_title[512] = "Book";
static char    g_doc_author[256] = "";

/* =========================================================================
 * Unicode & String Helpers
 * ========================================================================= */
static int normalize_char_to_buf(StrBuf *sb, int c) {
    /* Expand common typographic ligatures so text is clean & searchable */
    switch (c) {
        case 0xFB00: sb_append_str(sb, "ff");  return 1;
        case 0xFB01: sb_append_str(sb, "fi");  return 1;
        case 0xFB02: sb_append_str(sb, "fl");  return 1;
        case 0xFB03: sb_append_str(sb, "ffi"); return 1;
        case 0xFB04: sb_append_str(sb, "ffl"); return 1;
        case 0xFB05: sb_append_str(sb, "st");  return 1;
        case 0xFB06: sb_append_str(sb, "st");  return 1;
        /* Strip zero-width & control chars (except normal space) */
        case 0x200B: case 0x200C: case 0x200D: case 0xFEFF:
            return 0;
        case 0x00A0: case 0x2007: case 0x202F: case '\t':
            sb_append_char(sb, ' ');
            return 1;
        /* Normalize bullet glyphs from Wingdings/Symbol PUA */
        case 0x27A2: case 0x25CF: case 0x25AA: case 0x25B8: case 0x25BA:
        case 0x2023: case 0x2043: case 0x2219:
            sb_append_rune(sb, 0x2022);
            return 1;
        default:
            if (c >= 0xF000 && c <= 0xF0FF) {
                /* Common Symbol/Wingdings bullet codes */
                sb_append_rune(sb, 0x2022);
                return 1;
            }
            if (c < 0x20) return 0;
            sb_append_html_escaped_rune(sb, c);
            return 1;
    }
}

static void normalize_header_fp(const char *plain, StrBuf *out) {
    sb_clear(out);
    if (!plain) return;
    bool prev_sp = true;
    for (const char *p = plain; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isdigit(c)) {
            if (out->len == 0 || out->data[out->len - 1] != '#')
                sb_append_char(out, '#');
            prev_sp = false;
        } else if (isspace(c)) {
            if (!prev_sp) { sb_append_char(out, ' '); prev_sp = true; }
        } else {
            sb_append_char(out, (char)tolower(c));
            prev_sp = false;
        }
    }
    sb_trim_end(out);
}

static bool is_only_digits_or_roman(const char *s) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len > 7) return false;
    bool all_dig = true, all_rom = true;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isdigit(c)) all_dig = false;
        if (!strchr("ivxlcdmIVXLCDM", c)) all_rom = false;
    }
    return all_dig || (all_rom && len <= 5);
}

static bool ends_sentence(const char *s) {
    if (!s || !*s) return false;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '"' || s[n - 1] == '\'' ||
                     s[n - 1] == ')' || s[n - 1] == ']')) n--;
    if (n == 0) return false;
    /* Check UTF-8 closing curly quotes E2 80 9D / 99 */
    if (n >= 3 && (unsigned char)s[n - 3] == 0xE2 && (unsigned char)s[n - 2] == 0x80 &&
        ((unsigned char)s[n - 1] == 0x9D || (unsigned char)s[n - 1] == 0x99)) {
        n -= 3;
    }
    if (n == 0) return false;
    char c = s[n - 1];
    return c == '.' || c == '?' || c == '!' || c == ':' || c == ';';
}

/* Strip trailing hyphen/soft-hyphen for cross-line dehyphenation */
static bool strip_trailing_hyphen(StrBuf *para, const char *next_plain) {
    sb_trim_end(para);
    if (para->len < 2 || !next_plain || !*next_plain) return false;

    /* Find last visible char index before any trailing closing HTML tags */
    size_t m = para->len;
    while (m > 0 && para->data[m - 1] == '>') {
        while (m > 0 && para->data[m - 1] != '<') m--;
        if (m > 0) m--; /* step before '<' */
    }
    if (m < 2) return false;

    /* Soft hyphen UTF-8: C2 AD */
    if (m >= 2 && (unsigned char)para->data[m - 2] == 0xC2 && (unsigned char)para->data[m - 1] == 0xAD) {
        if (isupper((unsigned char)next_plain[0])) {      /* Radcliffe-/Brown: a real hyphen */
            para->data[m - 2] = '-';
            memmove(para->data + m - 1, para->data + m, para->len - m + 1);
            para->len -= 1;
            return true;
        }
        memmove(para->data + m - 2, para->data + m, para->len - m + 1);
        para->len -= 2;
        return true;
    }
    /* Unicode hyphen U+2010 / non-breaking hyphen U+2011: E2 80 90/91 */
    if (m >= 3 && (unsigned char)para->data[m - 3] == 0xE2 && (unsigned char)para->data[m - 2] == 0x80 &&
        ((unsigned char)para->data[m - 1] == 0x90 || (unsigned char)para->data[m - 1] == 0x91)) {
        if (islower((unsigned char)next_plain[0])) {
            memmove(para->data + m - 3, para->data + m, para->len - m + 1);
            para->len -= 3;
            return true;
        }
        return false;
    }
    /* ASCII hyphen preceded by ASCII letter and followed by lowercase letter */
    if (para->data[m - 1] == '-' && isalpha((unsigned char)para->data[m - 2]) &&
        islower((unsigned char)next_plain[0])) {
        /* Keep hyphen on common compound prefixes only if clearly ambiguous? Usually safe to join */
        memmove(para->data + m - 1, para->data + m, para->len - m + 1);
        para->len -= 1;
        return true;
    }
    /* real compound split across lines (Neo-/Functionalism): keep hyphen, add no space */
    if (para->data[m - 1] == '-' && isalpha((unsigned char)para->data[m - 2]) &&
        isupper((unsigned char)next_plain[0]))
        return true;
    return false;
}

static bool starts_with_ci(const char *s, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        s++; prefix++;
    }
    return true;
}

/* Detect list markers: returns 0 (none), 1 (bullet/ul), 2 (numbered/alpha/ol),
 * and optionally sets *prefix_len to byte count of marker + whitespace. */
static int detect_list_marker(const char *s, size_t *prefix_len) {
    if (!s || !*s) return 0;
    /* UTF-8 bullet • (E2 80 A2) */
    if ((unsigned char)s[0] == 0xE2 && (unsigned char)s[1] == 0x80 && (unsigned char)s[2] == 0xA2) {
        size_t k = 3;
        while (s[k] == ' ') k++;
        if (prefix_len) *prefix_len = k;
        return 1;
    }
    /* Dash bullet "- " or "– " (E2 80 93) */
    if ((s[0] == '-' || s[0] == '*' || s[0] == '+') && s[1] == ' ' && s[2] != '\0') {
        size_t k = 2;
        while (s[k] == ' ') k++;
        if (prefix_len) *prefix_len = k;
        return 1;
    }
    if ((unsigned char)s[0] == 0xE2 && (unsigned char)s[1] == 0x80 &&
        ((unsigned char)s[2] == 0x93 || (unsigned char)s[2] == 0x94) && s[3] == ' ') {
        size_t k = 4;
        while (s[k] == ' ') k++;
        if (prefix_len) *prefix_len = k;
        return 1;
    }
    /* Ordered list: (1), (a), (iv), 1), 1., a), iv) */
    const char *p = s;
    bool open_paren = false;
    if (*p == '(') { open_paren = true; p++; }
    size_t n = 0;
    while (n < 4 && p[n] && (isdigit((unsigned char)p[n]) || strchr("ivxIVX", p[n]))) n++;
    if (n == 0 && isalpha((unsigned char)*p) && (!p[1] || p[1] == ')' || p[1] == '.')) n = 1;
    if (n > 0 && n <= 4) {
        char close = p[n];
        if (close == ')' || (!open_paren && close == '.' && (p[n + 1] == ' ' || p[n + 1] == '\t'))) {
            /* Exclude decimal numbers like 1.5 or section headers like 1.2 */
            if (close == '.' && isdigit((unsigned char)p[n + 1])) return 0;
            /* Exclude single uppercase initial like "A. Einstein" unless short/paren */
            if (!open_paren && close == '.' && n == 1 && isupper((unsigned char)p[0]) && p[n + 1] == ' ' && isupper((unsigned char)p[n + 2]))
                return 0;
            size_t k = (size_t)(p - s) + n + 1;
            while (s[k] == ' ') k++;
            if (prefix_len) *prefix_len = k;
            return 2;
        }
    }
    return 0;
}

/* Strip leading bullet/marker from inline HTML string (matching plain prefix) */
static const char *skip_html_list_prefix(const char *html, size_t plain_prefix_len) {
    if (!html || !plain_prefix_len) return html;
    size_t skipped = 0;
    bool in_tag = false;
    const char *p = html;
    while (*p && skipped < plain_prefix_len) {
        if (*p == '<') { in_tag = true; p++; continue; }
        if (*p == '>') { in_tag = false; p++; continue; }
        if (in_tag) { p++; continue; }
        if (!strncmp(p, "&amp;", 5))       { p += 5; skipped++; continue; }
        if (!strncmp(p, "&lt;", 4))        { p += 4; skipped++; continue; }
        if (!strncmp(p, "&gt;", 4))        { p += 4; skipped++; continue; }
        if (!strncmp(p, "&quot;", 6))      { p += 6; skipped++; continue; }
        int rune = 0;
        int adv = fz_chartorune(&rune, p);
        p += adv;
        skipped += (size_t)adv;
    }
    while (*p == ' ') p++;
    /* Skip any empty closing tags left right after bullet */
    while (p[0] == '<' && p[1] == '/') {
        const char *gt = strchr(p, '>');
        if (!gt) break;
        p = gt + 1;
    }
    while (*p == ' ') p++;
    return p;
}

/* Detect numbered heading like "1.2 Title", "10.3.1 Title" -> returns level (2 or 3) or 0 */
static int numbered_heading_level(const char *s) {
    if (!s || !isdigit((unsigned char)s[0])) return 0;
    const char *p = s;
    int dots = 0;
    while (*p) {
        if (isdigit((unsigned char)*p)) { p++; continue; }
        if (*p == '.' && isdigit((unsigned char)p[1])) { dots++; p++; continue; }
        break;
    }
    if (dots == 0) return 0;
    if (*p != ' ' && *p != '\t' && *p != '.' && *p != ':') return 0;
    if (dots == 1) return 2;
    return 3;
}

static bool is_major_heading_keyword(const char *s) {
    return starts_with_ci(s, "Chapter ") || starts_with_ci(s, "Unit ") ||
           starts_with_ci(s, "Block ")   || starts_with_ci(s, "Part ") ||
           starts_with_ci(s, "Section ") || starts_with_ci(s, "Appendix ") ||
           starts_with_ci(s, "Module ")  || starts_with_ci(s, "Lecture ") ||
           starts_with_ci(s, "Preface")  || starts_with_ci(s, "Introduction") ||
           starts_with_ci(s, "Conclusion") || starts_with_ci(s, "Bibliography") ||
           starts_with_ci(s, "References") || starts_with_ci(s, "Glossary") ||
           starts_with_ci(s, "Contents") || starts_with_ci(s, "Table of Contents");
}

/* =========================================================================
 * Vector Path Walker (lines + filled light rectangles)
 * ========================================================================= */
typedef struct {
    fz_matrix m;
    fz_point  p, start;
    fz_rect   bbox;
    int       pts;
} Walk;

static void walk_seg(Walk *w, fz_point b) {
    fz_point a = fz_transform_point(w->p, w->m);
    fz_point c = fz_transform_point(b, w->m);
    if (fabsf(a.x - c.x) < 1.2f && fabsf(a.y - c.y) > 8.0f) {
        rv_push(&g_vlines, fz_make_rect(a.x, fminf(a.y, c.y), a.x, fmaxf(a.y, c.y)));
    } else if (fabsf(a.y - c.y) < 1.2f && fabsf(a.x - c.x) > 30.0f) {
        rv_push(&g_hlines, fz_make_rect(fminf(a.x, c.x), a.y, fmaxf(a.x, c.x), a.y));
    }
    w->bbox = fz_union_rect(w->bbox, fz_make_rect(fminf(a.x, c.x), fminf(a.y, c.y),
                                                   fmaxf(a.x, c.x), fmaxf(a.y, c.y)));
    w->p = b;
    w->pts++;
}

static void wk_mv(fz_context *c, void *a, float x, float y) {
    (void)c;
    Walk *w = a;
    w->p = w->start = fz_make_point(x, y);
    fz_point tp = fz_transform_point(w->p, w->m);
    if (w->pts == 0) w->bbox = fz_make_rect(tp.x, tp.y, tp.x, tp.y);
    else w->bbox = fz_union_rect(w->bbox, fz_make_rect(tp.x, tp.y, tp.x, tp.y));
    w->pts++;
}
static void wk_ln(fz_context *c, void *a, float x, float y) {
    (void)c;
    walk_seg(a, fz_make_point(x, y));
}
static void wk_cv(fz_context *c, void *a, float x1, float y1, float x2, float y2, float x, float y) {
    (void)c; (void)x1; (void)y1; (void)x2; (void)y2;
    ((Walk *)a)->p = fz_make_point(x, y);
}
static void wk_cl(fz_context *c, void *a) {
    (void)c;
    walk_seg(a, ((Walk *)a)->start);
}

static const fz_path_walker g_walker = {
    .moveto = wk_mv, .lineto = wk_ln, .curveto = wk_cv, .closepath = wk_cl
};

static bool is_light_fill(fz_context *ctx, fz_colorspace *cs, const float *col, float alpha) {
    if (!cs || !col || alpha < 0.05f) return false;
    float rgb[3] = {1.0f, 1.0f, 1.0f};
    fz_try(ctx) {
        fz_convert_color(ctx, cs, col, fz_device_rgb(ctx), rgb, NULL, fz_default_color_params);
    } fz_catch(ctx) {
        return false;
    }
    float lum = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    /* Accept tinted/shaded backgrounds, exclude pure white (page bg) and very dark fills */
    return lum >= 0.45f && lum <= 0.985f;
}

static void dev_fill_path(fz_context *ctx, fz_device *d, const fz_path *p, int eo,
                          fz_matrix m, fz_colorspace *cs, const float *col, float alpha, fz_color_params cp) {
    (void)d; (void)eo; (void)cp;
    Walk w = { .m = m, .bbox = fz_empty_rect, .pts = 0 };
    fz_walk_path(ctx, p, &g_walker, &w);
    float bw = w.bbox.x1 - w.bbox.x0;
    float bh = w.bbox.y1 - w.bbox.y0;
    /* Thin filled rectangles act like vector lines in many PDF generators (LaTeX/Word/Chromium) */
    if (bw <= 3.0f && bh > 8.0f) {
        float x = (w.bbox.x0 + w.bbox.x1) * 0.5f;
        rv_push(&g_vlines, fz_make_rect(x, w.bbox.y0, x, w.bbox.y1));
    } else if (bh <= 3.0f && bw > 30.0f) {
        float y = (w.bbox.y0 + w.bbox.y1) * 0.5f;
        rv_push(&g_hlines, fz_make_rect(w.bbox.x0, y, w.bbox.x1, y));
    } else if (bw > 80.0f && bh > 18.0f && is_light_fill(ctx, cs, col, alpha)) {
        rv_push(&g_shades, w.bbox);
    }
}

static void dev_stroke_path(fz_context *ctx, fz_device *d, const fz_path *p, const fz_stroke_state *s,
                            fz_matrix m, fz_colorspace *cs, const float *col, float alpha, fz_color_params cp) {
    (void)d; (void)s; (void)cs; (void)col; (void)alpha; (void)cp;
    Walk w = { .m = m, .bbox = fz_empty_rect, .pts = 0 };
    fz_walk_path(ctx, p, &g_walker, &w);
}

static int cmp_rect_y0(const void *a, const void *b) {
    float d = ((const fz_rect *)a)->y0 - ((const fz_rect *)b)->y0;
    return (d > 0) - (d < 0);
}
static int cmp_float(const void *a, const void *b) {
    float d = *(const float *)a - *(const float *)b;
    return (d > 0) - (d < 0);
}

/* Group touching vertical rules into tables (>=3 cols) and callout boxes (2 cols),
 * and also detect shaded callout boxes that don't have vertical sidebars. */
static void detect_regions(fz_rect pr, RegionVec *out) {
    out->len = 0;
    if (g_vlines.len > 1)
        qsort(g_vlines.items, g_vlines.len, sizeof *g_vlines.items, cmp_rect_y0);

    size_t i = 0;
    while (i < g_vlines.len) {
        fz_rect r = g_vlines.items[i];
        float xs[64];
        int nx = 0;
        for (; i < g_vlines.len && g_vlines.items[i].y0 <= r.y1 + 4.0f; i++) {
            fz_rect seg = g_vlines.items[i];
            int k;
            for (k = 0; k < nx && fabsf(xs[k] - seg.x0) > 4.0f; k++);
            if (k == nx && nx < 64) xs[nx++] = seg.x0;
            r.x0 = fminf(r.x0, seg.x0);
            r.x1 = fmaxf(r.x1, seg.x0);
            r.y1 = fmaxf(r.y1, seg.y1);
        }
        float rw = r.x1 - r.x0, rh = r.y1 - r.y0;
        /* Ignore full-page border frames */
        if (rw > pr.x1 * 0.94f && rh > pr.y1 * 0.88f) continue;
        if (nx >= 2 && rw > 80.0f && rh > 16.0f) {
            qsort(xs, (size_t)nx, sizeof(float), cmp_float);
            Region reg = {0};
            reg.r        = r;
            reg.v_cols   = nx;
            reg.is_table = (nx >= 3);
            reg.n_col_xs = nx;
            memcpy(reg.col_xs, xs, (size_t)nx * sizeof(float));
            /* Gather horizontal lines inside this region */
            float ys[128];
            int ny = 0;
            for (size_t h = 0; h < g_hlines.len; h++) {
                fz_rect hl = g_hlines.items[h];
                if (hl.y0 >= r.y0 - 4 && hl.y0 <= r.y1 + 4 && hl.x1 > r.x0 + 10 && hl.x0 < r.x1 - 10) {
                    int k;
                    for (k = 0; k < ny && fabsf(ys[k] - hl.y0) > 3.0f; k++);
                    if (k == ny && ny < 128) ys[ny++] = hl.y0;
                }
            }
            if (ny > 1) qsort(ys, (size_t)ny, sizeof(float), cmp_float);
            reg.h_rows   = ny;
            reg.n_row_ys = ny;
            memcpy(reg.row_ys, ys, (size_t)ny * sizeof(float));
            regv_push(out, reg);
        }
    }

    /* Add shaded callout rectangles not already covered by a table/region */
    for (size_t s = 0; s < g_shades.len; s++) {
        fz_rect sr = g_shades.items[s];
        float sw = sr.x1 - sr.x0, sh = sr.y1 - sr.y0;
        if (sw > pr.x1 * 0.94f && sh > pr.y1 * 0.85f) continue; /* page bg */
        if (sw < 90.0f || sh < 22.0f) continue;
        bool covered = false;
        for (size_t k = 0; k < out->len; k++) {
            fz_rect inter = fz_intersect_rect(sr, out->items[k].r);
            float ia = fz_is_empty_rect(inter) ? 0.0f : (inter.x1 - inter.x0) * (inter.y1 - inter.y0);
            if (ia > 0.5f * sw * sh) { covered = true; break; }
        }
        if (!covered) {
            Region reg = {0};
            reg.r        = sr;
            reg.shaded   = true;
            reg.is_table = false;
            regv_push(out, reg);
        }
    }
}

/* =========================================================================
 * Structured Text Extraction (bold, italic, mono, sup, sub)
 * ========================================================================= */
static void add_fragment(fz_context *ctx, LineVec *lv, fz_stext_char *from, fz_stext_char *to,
                         fz_rect box, float ref_base, float ref_size) {
    if (!from || from == to) return;

    StrBuf html, plain;
    sb_init(&html);
    sb_init(&plain);

    int cur_b = 0, cur_i = 0, cur_m = 0, cur_sup = 0, cur_sub = 0;
    int all_bold = 1, all_italic = 1, all_mono = 1;
    int seen_vis = 0;
    float max_sz = 0.0f, sum_sz = 0.0f;
    int n_sz = 0;
    float base_sum = 0.0f;
    int n_base = 0;

    for (fz_stext_char *ch = from; ch != to; ch = ch->next) {
        int c = ch->c;
        int is_sp = (c == ' ' || c == '\t' || c == 0x00A0);
        int cb = fz_font_is_bold(ctx, ch->font);
        int ci = fz_font_is_italic(ctx, ch->font);
        int cm = fz_font_is_monospaced(ctx, ch->font);

        /* Detect superscript / subscript relative to line reference baseline & size */
        int csup = 0, csub = 0;
        if (!is_sp && !g_scan && ref_size > 4.0f && ch->size < ref_size * 0.80f && ch->size > 2.5f) {
            float dy = ref_base - ch->origin.y; /* positive = higher on page */
            if (dy > ref_size * 0.16f && dy < ref_size * 1.1f) csup = 1;
            else if (dy < -ref_size * 0.08f && dy > -ref_size * 0.6f) csub = 1;
        }

        if (!is_sp) {
            seen_vis = 1;
            if (c != 0x2022) {
                if (!cb) all_bold = 0;
                if (!ci) all_italic = 0;
                if (!cm) all_mono = 0;
                if (!csup && !csub) {
                    if (ch->size > max_sz) max_sz = ch->size;
                    base_sum += ch->origin.y;
                    n_base++;
                }
                sum_sz += ch->size;
                n_sz++;
            }
        }

        if (!is_sp && (cb != cur_b || ci != cur_i || cm != cur_m || csup != cur_sup || csub != cur_sub)) {
            /* Close innermost to outermost */
            if (cur_sub) sb_append_str(&html, "</sub>");
            if (cur_sup) sb_append_str(&html, "</sup>");
            if (cur_m)   sb_append_str(&html, "</code>");
            if (cur_i)   sb_append_str(&html, "</i>");
            if (cur_b)   sb_append_str(&html, "</b>");
            /* Open outermost to innermost */
            if (cb)   sb_append_str(&html, "<b>");
            if (ci)   sb_append_str(&html, "<i>");
            if (cm)   sb_append_str(&html, "<code>");
            if (csup) sb_append_str(&html, "<sup>");
            if (csub) sb_append_str(&html, "<sub>");
            cur_b = cb; cur_i = ci; cur_m = cm; cur_sup = csup; cur_sub = csub;
        }

        normalize_char_to_buf(&html, c);
    }

    if (cur_sub) sb_append_str(&html, "</sub>");
    if (cur_sup) sb_append_str(&html, "</sup>");
    if (cur_m)   sb_append_str(&html, "</code>");
    if (cur_i)   sb_append_str(&html, "</i>");
    if (cur_b)   sb_append_str(&html, "</b>");

    if (!seen_vis) {
        sb_free(&html);
        sb_free(&plain);
        return;
    }

    html_to_plain(html.data, &plain, true);
    if (!plain.len) {
        sb_free(&html);
        sb_free(&plain);
        return;
    }

    float avg_sz = n_sz ? (sum_sz / n_sz) : ref_size;
    float final_sz = g_scan ? avg_sz : (max_sz > 0.0f ? max_sz : avg_sz);
    float final_base = n_base ? (base_sum / n_base) : ref_base;

    Line l = {0};
    l.r        = box;
    l.baseline = final_base;
    l.size     = final_sz;
    l.avg_size = avg_sz;
    l.bold     = all_bold;
    l.italic   = all_italic;
    l.mono     = all_mono;
    l.html     = html.data;
    l.plain    = plain.data;
    lv_push(lv, l);
}

/* Compute dominant baseline & size for an fz_stext_line so sup/sub detection is accurate */
static void line_ref_metrics(fz_stext_line *sl, float *out_base, float *out_size) {
    float sizes[256], bases[256];
    int n = 0;
    for (fz_stext_char *ch = sl->first_char; ch && n < 256; ch = ch->next) {
        if (ch->c == ' ' || ch->c == '\t') continue;
        sizes[n] = ch->size;
        bases[n] = ch->origin.y;
        n++;
    }
    if (!n) { *out_base = sl->bbox.y1; *out_size = 11.0f; return; }
    qsort(sizes, (size_t)n, sizeof(float), cmp_float);
    qsort(bases, (size_t)n, sizeof(float), cmp_float);
    /* Use 75th percentile size so occasional superscripts don't drag down ref size */
    *out_size = sizes[(n * 3) / 4];
    *out_base = bases[n / 2];
}

static void split_stext_words(fz_context *ctx, LineVec *lv, fz_stext_line *sl) {
    float ref_base, ref_size;
    line_ref_metrics(sl, &ref_base, &ref_size);
    fz_stext_char *from = NULL;
    fz_rect box = fz_empty_rect;
    float base = 0.0f;

    for (fz_stext_char *ch = sl->first_char; ; ch = ch->next) {
        int stop = !ch || ch->c == ' ' || ch->c == '\t' ||
                   (from && fabsf(ch->origin.y - base) > 2.5f);
        if (from && stop) {
            size_t before = lv->len;
            add_fragment(ctx, lv, from, ch, box, ref_base, ref_size);
            if (lv->len > before) {
                lv->items[before].r.y1 = base;
                lv->items[before].r.y0 = base - lv->items[before].size;
                lv->items[before].baseline = base;
            }
            from = NULL;
            box  = fz_empty_rect;
        }
        if (!ch) break;
        if (ch->c == ' ' || ch->c == '\t') continue;
        if (!from) { from = ch; base = ch->origin.y; }
        box = fz_union_rect(box, fz_rect_from_quad(ch->quad));
    }
}

static void split_stext_line(fz_context *ctx, LineVec *lv, fz_stext_line *sl) {
    float ref_base, ref_size;
    line_ref_metrics(sl, &ref_base, &ref_size);
    fz_stext_char *from = NULL;
    fz_rect box = fz_empty_rect;
    float right = 0.0f;
    float gap_thresh = fmaxf(8.5f, ref_size * 0.85f);

    for (fz_stext_char *ch = sl->first_char; ch; ch = ch->next) {
        if (ch->c == ' ' || ch->c == '\t') continue;
        fz_rect q = fz_rect_from_quad(ch->quad);
        if (from && q.x0 - right > gap_thresh) {
            add_fragment(ctx, lv, from, ch, box, ref_base, ref_size);
            from  = NULL;
            box   = fz_empty_rect;
        }
        if (!from) from = ch;
        box   = fz_union_rect(box, q);
        right = fmaxf(right, q.x1);
    }
    if (from) add_fragment(ctx, lv, from, NULL, box, ref_base, ref_size);
}

/* =========================================================================
 * Row Merging & Column Detection
 * ========================================================================= */
static int cmp_line_base(const void *a, const void *b) {
    float d = ((const Line *)a)->baseline - ((const Line *)b)->baseline;
    if (fabsf(d) > 0.01f) return (d > 0) - (d < 0);
    return (((const Line *)a)->r.x0 > ((const Line *)b)->r.x0) -
           (((const Line *)a)->r.x0 < ((const Line *)b)->r.x0);
}

static int cmp_line_x0(const void *a, const void *b) {
    float d = ((const Line *)a)->r.x0 - ((const Line *)b)->r.x0;
    return (d > 0) - (d < 0);
}

static void join_line_into(Line *dst, const Line *src, bool force_space) {
    StrBuf h, p;
    sb_init(&h);
    sb_init(&p);
    sb_append_str(&h, dst->html);
    float gap = src->r.x0 - dst->r.x1;
    bool need_sp = force_space || (gap > fmaxf(1.2f, dst->size * 0.14f));
    if (need_sp) sb_append_char(&h, ' ');
    sb_append_str(&h, src->html);
    html_to_plain(h.data, &p, true);

    free(dst->html);
    free(dst->plain);
    dst->html     = h.data;
    dst->plain    = p.data;
    dst->r        = fz_union_rect(dst->r, src->r);
    dst->size     = fmaxf(dst->size, src->size);
    dst->avg_size = (dst->avg_size + src->avg_size) * 0.5f;
    dst->bold    &= src->bold;
    dst->italic  &= src->italic;
    dst->mono    &= src->mono;
}

/* Scan mode: merge word fragments sharing a baseline into visual lines */
static void merge_scan_rows(LineVec *lv) {
    if (lv->len <= 1) return;
    qsort(lv->items, lv->len, sizeof *lv->items, cmp_line_base);
    size_t w = 0;
    for (size_t i = 0, e; i < lv->len; i = e) {
        for (e = i + 1; e < lv->len &&
             lv->items[e].baseline - lv->items[e - 1].baseline < 2.8f &&
             lv->items[e].baseline - lv->items[i].baseline < 6.0f; e++);
        qsort(lv->items + i, e - i, sizeof *lv->items, cmp_line_x0);
        Line row = lv->items[i];
        lv->items[i].html  = NULL;
        lv->items[i].plain = NULL;
        for (size_t j = i + 1; j < e; j++) {
            join_line_into(&row, &lv->items[j], false);
            free(lv->items[j].html);  lv->items[j].html  = NULL;
            free(lv->items[j].plain); lv->items[j].plain = NULL;
        }
        lv->items[w++] = row;
    }
    lv->len = w;
}

/* Detect column start positions using narrow-line left edges */
static int find_column_starts(const LineVec *lv, size_t a, size_t b, float W, int min_hits, float xs[4]) {
    int n = 0;
    float min_gap = fmaxf(55.0f, W * 0.16f);
    for (float p = 0; p < W && n < 4; p += 4.0f) {
        int hits = 0;
        for (size_t i = a; i < b; i++) {
            const Line *l = &lv->items[i];
            float lw = l->r.x1 - l->r.x0;
            if (l->r.x0 >= p && l->r.x0 < p + 10.0f && lw < W * 0.44f) hits++;
        }
        if (hits >= min_hits) {
            xs[n++] = p;
            p += min_gap;
        }
    }
    return n;
}

/* Merge adjacent same-baseline fragments unless separated by a wide gutter */
static void merge_same_line(LineVec *lv, bool columnar) {
    if (lv->len <= 1) return;
    qsort(lv->items, lv->len, sizeof *lv->items, cmp_line_base);
    for (size_t i = 0, e; i < lv->len; i = e) {
        float tol = g_scan ? 5.0f : 3.2f;
        for (e = i + 1; e < lv->len && lv->items[e].baseline - lv->items[i].baseline <= tol; e++);
        qsort(lv->items + i, e - i, sizeof *lv->items, cmp_line_x0);
    }
    size_t w = 0;
    float y_tol = g_scan ? 5.0f : 3.2f;
    for (size_t i = 0; i < lv->len; i++) {
        if (w > 0) {
            Line *p = &lv->items[w - 1];
            Line *c = &lv->items[i];
            float gap = c->r.x0 - p->r.x1;
            float max_gap = columnar ? fmaxf(6.0f, p->size * 0.7f) : fmaxf(40.0f, p->size * 3.5f);
            float pw = p->r.x1 - p->r.x0;
            if (fabsf(p->baseline - c->baseline) <= y_tol && p->box == c->box &&
                (gap < max_gap || (pw < 28.0f && gap < 22.0f))) {
                join_line_into(p, c, gap > 1.2f);
                free(c->html);  c->html  = NULL;
                free(c->plain); c->plain = NULL;
                continue;
            }
        }
        lv->items[w++] = lv->items[i];
    }
    lv->len = w;
}

static bool line_spans_columns(const Line *l, float W) {
    return (l->r.x1 - l->r.x0) > W * 0.46f || l->size > g_doc_body * 1.28f;
}

static void reorder_columns(LineVec *lv, float W) {
    if (lv->len < 4) return;
    Line *tmp = malloc(lv->len * sizeof *tmp);
    if (!tmp) return;

    for (size_t s = 0, e; s < lv->len; s = e + 1) {
        for (e = s; e < lv->len && !line_spans_columns(&lv->items[e], W); e++);
        if (e - s >= 6) {
            float xs[4];
            int nc = find_column_starts(lv, s, e, W, 3, xs);
            if (nc >= 2) {
                size_t k = 0;
                for (int c = 0; c < nc; c++) {
                    for (size_t i = s; i < e; i++) {
                        int in = 0;
                        while (in + 1 < nc && lv->items[i].r.x0 >= xs[in + 1] - 6.0f) in++;
                        if (in == c) {
                            tmp[k] = lv->items[i];
                            tmp[k].col = c;
                            k++;
                        }
                    }
                }
                memcpy(lv->items + s, tmp, k * sizeof *tmp);
            }
        }
    }
    free(tmp);
}

/* =========================================================================
 * Pass 1: Document-Wide OCR Detection, Body Font Size & Header/Footer Map
 * ========================================================================= */
static void flatten_outline(fz_outline *o, int level) {
    for (; o; o = o->next) {
        if (o->title && *o->title) {
            ov_push(&g_outline, o->title, o->page.page, level);
        }
        if (o->down) flatten_outline(o->down, level + 1);
    }
}

typedef struct { fz_device super; int shown, hidden; } InkDev;
static void ink_fill(fz_context *c, fz_device *d, const fz_text *t, fz_matrix m, fz_colorspace *cs,
                     const float *col, float a, fz_color_params cp) { ((InkDev*)d)->shown++; }
static void ink_stroke(fz_context *c, fz_device *d, const fz_text *t, const fz_stroke_state *st, fz_matrix m,
                       fz_colorspace *cs, const float *col, float a, fz_color_params cp) { ((InkDev*)d)->shown++; }
static void ink_hidden(fz_context *c, fz_device *d, const fz_text *t, fz_matrix m) { ((InkDev*)d)->hidden++; }
static bool page_is_picture(fz_context *ctx, fz_page *pg) {
    InkDev *d = fz_new_derived_device(ctx, InkDev);
    d->super.fill_text = ink_fill; d->super.stroke_text = ink_stroke; d->super.ignore_text = ink_hidden;
    bool r = false;
    fz_var(r);
    fz_try(ctx) {
        fz_run_page(ctx, pg, &d->super, fz_identity, NULL);
        fz_close_device(ctx, &d->super);
        r = d->shown == 0 || d->hidden > d->shown;
    } fz_always(ctx) fz_drop_device(ctx, &d->super);
    fz_catch(ctx) fz_rethrow(ctx);
    return r;
}

static bool in_table_at(const RegionVec *r, int id) { return id > 0 && r->items[id - 1].is_table; }

static void pass1_analyze(fz_context *ctx, fz_document *doc, int p_start, int p_end) {
    /* 1. Metadata */
    char buf[512] = "";
    if (g_cfg.title_override && *g_cfg.title_override) {
        snprintf(g_doc_title, sizeof g_doc_title, "%s", g_cfg.title_override);
    } else if (fz_lookup_metadata(ctx, doc, "info:Title", buf, sizeof buf) > 0 && *buf) {
        snprintf(g_doc_title, sizeof g_doc_title, "%s", buf);
    }
    buf[0] = '\0';
    if (fz_lookup_metadata(ctx, doc, "info:Author", buf, sizeof buf) > 0 && *buf) {
        snprintf(g_doc_author, sizeof g_doc_author, "%s", buf);
    }

    /* 2. Producer-based OCR detection */
    char prod[256] = "";
    fz_lookup_metadata(ctx, doc, "info:Producer", prod, sizeof prod);
    bool prod_scan = strstr(prod, "ClearScan") || strstr(prod, "Paper Capture") ||
                     strstr(prod, "OCR") || strstr(prod, "Tesseract") ||
                     strstr(prod, "ABBYY") || strstr(prod, "FineReader") ||
                     strstr(prod, "CamScanner") || strstr(prod, "OmniPage") ||
                     strstr(prod, "ocrmypdf") || strstr(prod, "Adobe Scan");

    /* 3. Load PDF outline if present */
    fz_outline *ol = NULL;
    fz_try(ctx) { ol = fz_load_outline(ctx, doc); } fz_catch(ctx) { ol = NULL; }
    if (ol) { flatten_outline(ol, 1); fz_drop_outline(ctx, ol); }

    /* 4. Sample pages for body font size, full-page image count & running headers/footers */
    int n_pages = p_end - p_start;
    int full_img_pages = 0;
    float *sizes = NULL, *doc_x0 = NULL, *doc_x1 = NULL;
    size_t sz_len = 0, sz_cap = 0, m_len = 0, m_cap = 0;
    StrBuf fp;
    sb_init(&fp);
    int sample_step = n_pages > 80 ? (n_pages / 40) : 1;
    fz_var(sizes); fz_var(doc_x0); fz_var(doc_x1); fz_var(sz_len); fz_var(sz_cap);
    fz_var(m_len); fz_var(m_cap); fz_var(full_img_pages);

    for (int p = p_start; p < p_end; p++) {
        fz_page *pg = NULL;
        fz_stext_page *st = NULL;
        fz_var(pg);
        fz_var(st);
        fz_try(ctx) {
            pg = fz_load_page(ctx, doc, p);
            fz_rect pr = fz_bound_page(ctx, pg);
            fz_stext_options opt = { .flags = FZ_STEXT_PRESERVE_IMAGES | FZ_STEXT_MEDIABOX_CLIP, .scale = 1.0f };
            st = fz_new_stext_page_from_page(ctx, pg, &opt);

            bool has_full_img = false;
            for (fz_stext_block *b = st->first_block; b; b = b->next) {
                if (b->type == FZ_STEXT_BLOCK_IMAGE) {
                    float iw = b->bbox.x1 - b->bbox.x0, ih = b->bbox.y1 - b->bbox.y0;
                    if (iw > pr.x1 * 0.80f && ih > pr.y1 * 0.80f && page_is_picture(ctx, pg)) has_full_img = true;
                } else if (b->type == FZ_STEXT_BLOCK_TEXT) {
                    for (fz_stext_line *sl = b->u.t.first_line; sl; sl = sl->next) {
                        /* Fingerprint top/bottom band text for running header/footer detection */
                        float cy = (sl->bbox.y0 + sl->bbox.y1) * 0.5f;
                        bool in_top = (cy < pr.y1 * 0.12f);
                        bool in_bot = (cy > pr.y1 * 0.88f);
                        if (in_top || in_bot) {
                            StrBuf lt; sb_init(&lt);
                            for (fz_stext_char *ch = sl->first_char; ch; ch = ch->next) {
                                if (ch->c >= 0x20) sb_append_rune(&lt, ch->c);
                            }
                            sb_collapse_ws(&lt);
                            if (lt.len > 0 && lt.len <= 110) {
                                normalize_header_fp(lt.data, &fp);
                                if (in_top) hfp_bump(&g_top_fp, fp.data, p);
                                if (in_bot) hfp_bump(&g_bot_fp, fp.data, p);
                            }
                            sb_free(&lt);
                        }
                        /* Sample body font sizes */
                        if (((p - p_start) % sample_step) == 0 && !in_top && !in_bot) {
                            int ch_cnt = 0;
                            float sum = 0;
                            for (fz_stext_char *ch = sl->first_char; ch; ch = ch->next) {
                                if (ch->c != ' ' && ch->size >= 6.0f && ch->size <= 36.0f) {
                                    sum += ch->size; ch_cnt++;
                                }
                            }
                            if (ch_cnt >= 15) {
                                if (sz_len == sz_cap) {
                                    size_t ncap = sz_cap ? sz_cap * 2 : 512;
                                    float *np = realloc(sizes, ncap * sizeof(float));
                                    if (np) { sizes = np; sz_cap = ncap; }
                                }
                                if (sz_len < sz_cap) sizes[sz_len++] = sum / ch_cnt;
                                if ((sl->bbox.x1 - sl->bbox.x0) > pr.x1 * 0.45f) {
                                    if (m_len == m_cap) {
                                        size_t ncap = m_cap ? m_cap * 2 : 512;
                                        float *nx0 = realloc(doc_x0, ncap * sizeof(float));
                                        float *nx1 = realloc(doc_x1, ncap * sizeof(float));
                                        if (nx0) doc_x0 = nx0;
                                        if (nx1) doc_x1 = nx1;
                                        if (nx0 && nx1) m_cap = ncap;
                                    }
                                    if (m_len < m_cap) { doc_x0[m_len] = sl->bbox.x0; doc_x1[m_len] = sl->bbox.x1; m_len++; }
                                }
                            }
                        }
                    }
                }
            }
            if (has_full_img) full_img_pages++;
        } fz_catch(ctx) {
            /* skip corrupt page during analysis */
        }
        if (st) fz_drop_stext_page(ctx, st);
        if (pg) fz_drop_page(ctx, pg);
    }

    if (sz_len > 0) {
        qsort(sizes, sz_len, sizeof(float), cmp_float);
        /* Median line size approximates true body text across the whole book */
        g_doc_body = sizes[sz_len / 2];
        if (g_doc_body < 7.0f || g_doc_body > 22.0f) g_doc_body = 11.0f;
    }
    if (m_len >= 4) {
        qsort(doc_x0, m_len, sizeof(float), cmp_float);
        qsort(doc_x1, m_len, sizeof(float), cmp_float);
        g_doc_col_l = doc_x0[m_len / 2];
        g_doc_col_r = doc_x1[(m_len * 3) / 4];
    }
    free(sizes); free(doc_x0); free(doc_x1);
    sb_free(&fp);

    if (g_cfg.force_scan >= 0) {
        g_scan = (g_cfg.force_scan != 0);
    } else {
        g_scan = prod_scan || (n_pages >= 2 && full_img_pages * 2 >= n_pages);
    }

    /* Repeated header/footer threshold: >= 3 pages (or 30% of document for larger books) */
    g_hf_threshold = n_pages >= 10 ? (int)ceilf(n_pages * 0.28f) : (n_pages >= 4 ? 3 : 999);
    if (g_hf_threshold < 3 && n_pages >= 4) g_hf_threshold = 3;
}

/* =========================================================================
 * Semantic Block Writer (Paragraphs, Headings, Lists, Quotes, Code, Notes)
 * ========================================================================= */
static void close_list(void) {
    if (g_list_mode == 1) fputs("</ul>\n", g_out);
    else if (g_list_mode == 2) fputs("</ol>\n", g_out);
    g_list_mode = 0;
}

static void flush_para(void) {
    if (strcmp(g_tag, "pre")) sb_collapse_ws(&g_para);
    if (!g_para.len) return;

    StrBuf plain; sb_init(&plain);
    html_to_plain(g_para.data, &plain, true);
    if (!plain.len || !strcmp(plain.data, "\xE2\x80\xA2")) {
        sb_clear(&g_para);
        sb_free(&plain);
        return;
    }

    if (g_tag[0] == 'h') {
        close_list();
        int lvl = g_tag[1] - '0';
        if (lvl < 1) lvl = 1;
        if (lvl > 4) lvl = 4;
        const char *toc_attr = (lvl <= 3 || isdigit((unsigned char)plain.data[0])) ? " data-toc" : "";
        fprintf(g_out, "<h%d id=\"h%d\"%s data-lvl=\"%d\">%s</h%d>\n",
                lvl, g_toc_id, toc_attr, lvl, g_para.data, lvl);
        g_toc_id++;
        g_last_was_block = true;
    } else if (!strcmp(g_tag, "pre")) {
        close_list();
        fputs("<pre><code>", g_out);      /* drop tags, keep entities and newlines */
        bool tag = false;
        for (const char *c = g_para.data; *c; c++) {
            if (*c == '<') tag = true;
            else if (*c == '>') tag = false;
            else if (!tag) fputc(*c, g_out);
        }
        fputs("</code></pre>\n", g_out);
        g_last_was_block = true;
    } else if (!strcmp(g_tag, "li-ul") || !strcmp(g_tag, "li-ol")) {
        int want = (g_tag[3] == 'u') ? 1 : 2;
        if (g_list_mode != want) {
            close_list();
            fprintf(g_out, want == 1 ? "<ul>\n" : "<ol>\n");
            g_list_mode = want;
        }
        size_t pfx = 0;
        detect_list_marker(plain.data, &pfx);
        const char *body = skip_html_list_prefix(g_para.data, pfx);
        fprintf(g_out, "<li>%s</li>\n", body && *body ? body : g_para.data);
        g_last_was_block = true;
    } else if (!strcmp(g_tag, "blockquote")) {
        close_list();
        fprintf(g_out, "<blockquote><p>%s</p></blockquote>\n", g_para.data);
        g_last_was_block = true;
    } else {
        close_list();
        if (g_pbox) {
            fprintf(g_out, "<aside class=\"callout\"><p>%s</p></aside>\n", g_para.data);
            g_last_was_block = true;
        } else {
            fprintf(g_out, "<p%s>%s</p>\n", g_last_was_block ? " class=\"first\"" : "", g_para.data);
            g_last_was_block = false;
        }
    }

    sb_clear(&g_para);
    sb_free(&plain);
}

static void flush_endnotes(void) {
    if (g_notes.len > 0) {
        close_list();
        fprintf(g_out, "<section class=\"footnotes\"><h3>Notes</h3>%s</section>\n", g_notes.data);
        sb_clear(&g_notes);
        g_last_was_block = true;
    }
}

/* Match a candidate heading against the PDF outline (if any) */
static int match_outline_level(const char *plain, int page) {
    if (!plain || strlen(plain) < 2) return 0;
    for (size_t i = 0; i < g_outline.len; i++) {
        OutlineItem *it = &g_outline.items[i];
        if (abs(it->page - page) <= 1 && !strcasecmp(it->title, plain)) {
            int lvl = it->level;
            return lvl > 4 ? 4 : (lvl < 1 ? 1 : lvl);
        }
    }
    return 0;
}

static void emit_text_line(const Line *l, int page, float col_left, float col_right, float page_body) {
    const char *s = l->plain;
    if (!s || !*s) return;
    size_t slen = strlen(s);
    float body = page_body > 6.0f ? page_body : g_doc_body;

    /* Determine semantic tag */
    const char *want = "p";
    int ol_lvl = match_outline_level(s, page);
    int num_lvl = numbered_heading_level(s);
    size_t list_pfx = 0;
    int list_kind = detect_list_marker(s, &list_pfx);

    bool short_line = (l->r.x1 < col_right - 22.0f) || slen < 90;
    bool centered = (l->r.x0 - col_left > 18.0f) && (col_right - l->r.x1 > 18.0f) &&
                    fabsf((l->r.x0 + l->r.x1) - (col_left + col_right)) < 48.0f;

    /* Merge "Chapter" + "1" or "Block" + "2" split across two lines */
    if (g_para.len > 0 && slen <= 5 && is_only_digits_or_roman(s) && l->size > body * 1.35f) {
        StrBuf pw; sb_init(&pw);
        html_to_plain(g_para.data, &pw, true);
        if (!strcasecmp(pw.data, "Chapter") || !strcasecmp(pw.data, "Unit") ||
            !strcasecmp(pw.data, "Block") || !strcasecmp(pw.data, "Part") ||
            !strcasecmp(pw.data, "Section") || !strcasecmp(pw.data, "Module")) {
            sb_append_char(&g_para, ' ');
            sb_append_str(&g_para, l->html);
            strcpy(g_tag, "h1");
            flush_para();
            sb_free(&pw);
            return;
        }
        sb_free(&pw);
    }

    if (ol_lvl > 0 && slen < 140) {
        static const char *htags[5] = {"p", "h1", "h2", "h3", "h4"};
        want = htags[ol_lvl];
    } else if (l->mono && !l->bold && slen > 0) {
        want = "pre";
    } else if (l->size > body * 1.55f && slen < 160 && !list_kind) {
        want = "h1";
    } else if (l->size > body * 1.24f && (l->bold || centered) && slen < 160 && !list_kind) {
        want = "h2";
    } else if (l->bold && num_lvl > 0 && slen < 140) {
        want = (num_lvl == 2) ? "h2" : "h3";
    } else if (l->bold && is_major_heading_keyword(s) && slen < 100 && !ends_sentence(s)) {
        want = "h2";
    } else if (l->bold && short_line && slen >= 3 && slen < 90 && !list_kind && !ends_sentence(s)) {
        want = "h3";
    } else if (list_kind == 1) {
        want = "li-ul";
    } else if (list_kind == 2 && !l->bold) {
        want = "li-ol";
    } else if (!l->box && l->r.x0 > col_left + 22.0f && l->r.x1 < col_right - 22.0f &&
               l->size <= body * 1.01f && !centered && !list_kind && (l->italic || slen >= 45)) {
        want = "blockquote";
    }

    bool prev_end = ends_sentence(g_prev_plain_tail);
    bool brk = (g_para.len == 0) || strcmp(want, g_tag) != 0 || (l->box != g_pbox) ||
               (fabsf(l->size - g_prev_size) > 1.2f && want[0] != 'h');

    if (!brk && !strcmp(want, "p")) {
        if (page == g_prev_page && l->col == g_prev_col) {
            float vgap = l->r.y0 - g_prev_y1;
            bool large_gap = (vgap > l->size * 0.55f);
            bool first_indent = (l->r.x0 > g_prev_x0 + 9.0f && prev_end);
            bool new_outdent = (l->r.x0 < g_prev_x0 - 9.0f);
            bool short_prev_end = (prev_end && g_prev_x1 < col_right - 36.0f);
            brk = large_gap || first_indent || new_outdent || short_prev_end;
        } else {
            /* Cross-page or cross-column transition: join broken sentences seamlessly */
            brk = prev_end && !islower((unsigned char)s[0]);
        }
    } else if (!brk && !strcmp(want, "pre")) {
        /* Preserve line breaks inside code blocks */
        sb_append_char(&g_para, '\n');
        sb_append_str(&g_para, l->html);
        g_prev_page = page; g_prev_col = l->col;
        g_prev_y1 = l->r.y1; g_prev_x0 = l->r.x0; g_prev_x1 = l->r.x1;
        g_prev_size = l->size;
        return;
    } else if (!brk && want[0] == 'h') {
        /* Merge wrapped multi-line heading */
        if (page != g_prev_page || l->r.y0 - g_prev_y1 > l->size * 1.15f || num_lvl > 0)
            brk = true;
    } else if (!brk && (want[0] == 'l' && want[1] == 'i')) {
        /* Always start a new list item on a new marker */
        if (list_kind != 0) brk = true;
    }

    if (brk) {
        flush_para();
        strncpy(g_tag, want, sizeof g_tag - 1);
        g_tag[sizeof g_tag - 1] = '\0';
        g_pbox = l->box;
    }

    if (g_para.len > 0) {
        if (!strip_trailing_hyphen(&g_para, s)) {
            sb_append_char(&g_para, ' ');
        }
    }
    sb_append_str(&g_para, l->html);

    g_prev_page = page;
    g_prev_col  = l->col;
    g_prev_y1   = l->r.y1;
    g_prev_x0   = l->r.x0;
    g_prev_x1   = l->r.x1;
    g_prev_size = l->size;
    size_t tail = slen > 60 ? slen - 60 : 0;
    strncpy(g_prev_plain_tail, s + tail, sizeof g_prev_plain_tail - 1);
    g_prev_plain_tail[sizeof g_prev_plain_tail - 1] = '\0';
}

static void emit_scan_line(const Line *l, int page, float left, float right, float body) {
    const char *s = l->plain;
    if (!s || !*s) return;
    int letters = 0, lower = 0;
    for (const char *c = s; *c; c++) {
        if (isalpha((unsigned char)*c)) letters++;
        if (islower((unsigned char)*c)) lower++;
    }
    bool centered = (l->r.x0 - left > 16.0f) && (right - l->r.x1 > 16.0f) &&
                    fabsf((l->r.x0 + l->r.x1) - (left + right)) < 44.0f;
    const char *want = ((letters >= 4 && !lower && centered) ||
                        (l->size > body * 1.32f && centered)) ? "h1" : "p";

    bool prev_end = ends_sentence(g_prev_plain_tail);
    bool brk = (g_para.len == 0) || strcmp(want, g_tag) != 0;
    if (!brk && page == g_prev_page && l->baseline - g_prev_y1 > fmaxf(body * 2.6f, l->size * 2.0f)) brk = true;
    if (!brk && *want == 'p') {
        float dx = l->r.x0 - (page == g_prev_page ? g_prev_x0 : left);
        brk = dx > 7.0f || (prev_end && (dx < -7.0f || g_prev_x1 < right - 32.0f)) ||
              (page == g_prev_page && l->baseline - g_prev_y1 > body * 2.0f);
    }
    if (brk) {
        flush_para();
        if (want[0] == 'h' && g_tag[0] != 'h') flush_endnotes();
        strncpy(g_tag, want, sizeof g_tag - 1);
        g_pbox = 0;
    }

    if (g_para.len > 0) {
        if (!strip_trailing_hyphen(&g_para, s)) {
            sb_append_char(&g_para, ' ');
        }
    }
    sb_append_str(&g_para, l->html);

    g_prev_page = page;
    g_prev_y1   = l->baseline;
    g_prev_x0   = l->r.x0;
    g_prev_x1   = l->r.x1;
    g_prev_size = l->size;
    size_t slen = strlen(s);
    size_t tail = slen > 60 ? slen - 60 : 0;
    strncpy(g_prev_plain_tail, s + tail, sizeof g_prev_plain_tail - 1);
    g_prev_plain_tail[sizeof g_prev_plain_tail - 1] = '\0';
}

/* =========================================================================
 * Native HTML Table Extraction (for simple clean gridded tables)
 * ========================================================================= */
static bool try_emit_html_table(const Region *reg, const LineVec *all_lines, int reg_id) {
    if (!reg->is_table || reg->n_col_xs < 3 || reg->n_row_ys < 2) return false;
    int ncols = reg->n_col_xs - 1;
    int nrows = reg->n_row_ys - 1;
    if (ncols < 2 || ncols > 12 || nrows < 1 || nrows > 80) return false;

    /* Collect fragments inside this table region */
    size_t n_cells = (size_t)nrows * (size_t)ncols;
    StrBuf *cells = calloc(n_cells, sizeof(StrBuf));
    if (!cells) return false;
    int filled = 0;
    float *last_y = calloc(n_cells, sizeof *last_y);
    int *depth = calloc(n_cells, sizeof *depth);
    bool stacked = false;     /* many lines in one cell = rows without rules: keep it as a picture */

    for (size_t i = 0; i < all_lines->len; i++) {
        const Line *l = &all_lines->items[i];
        if (l->box != reg_id) continue;
        float cx = (l->r.x0 + l->r.x1) * 0.5f;
        float cy = (l->r.y0 + l->r.y1) * 0.5f;
        int col = -1, row = -1;
        for (int c = 0; c < ncols; c++) {
            if (cx >= reg->col_xs[c] - 4 && cx <= reg->col_xs[c + 1] + 4) { col = c; break; }
        }
        for (int r = 0; r < nrows; r++) {
            if (cy >= reg->row_ys[r] - 4 && cy <= reg->row_ys[r + 1] + 4) { row = r; break; }
        }
        if (col < 0 || row < 0) continue;
        StrBuf *cell = &cells[(size_t)row * (size_t)ncols + (size_t)col];
        size_t at = (size_t)row * (size_t)ncols + (size_t)col;
        if (last_y && depth && fabsf(cy - last_y[at]) > 4) { last_y[at] = cy; if (++depth[at] > 4) stacked = true; }
        if (cell->len == 0) filled++;
        else sb_append_char(cell, ' ');
        sb_append_str(cell, l->html);
    }

    free(last_y);
    free(depth);
    if (stacked) {
        for (size_t i = 0; i < n_cells; i++) sb_free(&cells[i]);
        free(cells);
        return false;
    }

    /* Require reasonable fill ratio; sparse/complex tables fall back to crisp PNG */
    if (filled < nrows || filled * 4 < (int)n_cells) {
        for (size_t k = 0; k < n_cells; k++) sb_free(&cells[k]);
        free(cells);
        return false;
    }

    flush_para();
    close_list();
    g_tbl_count++;
    fprintf(g_out, "<div class=\"tbl-wrap\" role=\"region\" aria-label=\"Table %d\">\n<table>\n", g_tbl_count);
    for (int r = 0; r < nrows; r++) {
        if (r == 0) fputs("<thead>\n", g_out);
        if (r == 1) fputs("<tbody>\n", g_out);
        fputs("<tr>", g_out);
        const char *cell_tag = (r == 0) ? "th" : "td";
        for (int c = 0; c < ncols; c++) {
            StrBuf *cell = &cells[(size_t)r * (size_t)ncols + (size_t)c];
            sb_collapse_ws(cell);
            fprintf(g_out, "<%s>%s</%s>", cell_tag, cell->data ? cell->data : "", cell_tag);
        }
        fputs("</tr>\n", g_out);
        if (r == 0) fputs("</thead>\n", g_out);
    }
    if (nrows > 1) fputs("</tbody>\n", g_out);
    fputs("</table>\n</div>\n", g_out);
    g_last_was_block = true;

    for (size_t k = 0; k < n_cells; k++) sb_free(&cells[k]);
    free(cells);
    return true;
}

/* =========================================================================
 * Responsive Figure Renderer (inline book-style + tap-to-zoom lightbox)
 * ========================================================================= */
static void emit_figure(fz_context *ctx, fz_page *pg, fz_rect pr, fz_rect r, const char *kind) {
    flush_para();
    close_list();
    fz_rect clipped = fz_intersect_rect(fz_expand_rect(r, 2.0f), pr);
    if (fz_is_empty_rect(clipped)) return;
    float rw = clipped.x1 - clipped.x0;
    float rh = clipped.y1 - clipped.y0;
    if (rw < 16.0f || rh < 16.0f) return;

    /* Dynamic DPI scaling: sharp on mobile Retina without blowing up HTML file size */
    float scale = 2.5f;
    if (rw * scale > (float)g_cfg.max_img_width)
        scale = (float)g_cfg.max_img_width / rw;
    if (scale < 0.75f) scale = 0.75f;

    int num = !strcmp(kind, "table") ? ++g_tbl_count : ++g_fig_count;
    fz_pixmap *px = NULL;
    fz_buffer *png = NULL;
    fz_buffer *outb = NULL;
    fz_var(px);
    fz_var(png);
    fz_var(outb);
    fz_device *d = NULL;
    fz_var(d);

    fz_try(ctx) {
        fz_matrix m = fz_scale(scale, scale);
        fz_irect ibox = fz_round_rect(fz_transform_rect(clipped, m));
        px = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), ibox, NULL, 0);
        fz_clear_pixmap_with_value(ctx, px, 255);
        d = fz_new_draw_device(ctx, fz_identity, px);
        fz_run_page(ctx, pg, d, m, NULL);
        fz_close_device(ctx, d);

        png = fz_new_buffer_from_pixmap_as_png(ctx, px, fz_default_color_params);
        outb = fz_new_buffer(ctx, 1024);

        if (g_cfg.hide_figures) {
            fz_append_printf(ctx, outb,
                "<button class=\"fig-btn\" onclick=\"openFig(this)\">View %s %d</button>"
                "<template><img alt=\"%s %d\" src=\"data:image/png;base64,",
                kind, num, kind, num);
            fz_append_base64_buffer(ctx, outb, png, 0);
            fz_append_string(ctx, outb, "\"></template>\n");
        } else {
            fz_append_printf(ctx, outb,
                "<figure class=\"fig\" data-kind=\"%s\">"
                "<img loading=\"lazy\" decoding=\"async\" alt=\"%s %d\" "
                "onclick=\"zoomImg(this)\" src=\"data:image/png;base64,",
                kind, kind, num);
            fz_append_base64_buffer(ctx, outb, png, 0);
            fz_append_printf(ctx, outb,
                "\"><figcaption>%s %d &middot; tap to zoom</figcaption></figure>\n",
                !strcmp(kind, "table") ? "Table" : "Figure", num);
        }
        unsigned char *data = NULL;
        size_t len = fz_buffer_storage(ctx, outb, &data);
        fwrite(data, 1, len, g_out);
        g_last_was_block = true;
    } fz_catch(ctx) {
        /* ignore single figure render failure so rest of book completes */
    }
    fz_drop_device(ctx, d);
    if (outb) fz_drop_buffer(ctx, outb);
    if (png)  fz_drop_buffer(ctx, png);
    if (px)   fz_drop_pixmap(ctx, px);
}

/* =========================================================================
 * Page Processing (Pass 2)
 * ========================================================================= */
typedef struct {
    fz_rect r;
    int     kind; /* 0 = image, 1 = table region */
    int     idx;  /* index into imgs[] or regs[] */
    bool    used;
} FloatItem;

static int cmp_float_item_y(const void *a, const void *b) {
    float d = ((const FloatItem *)a)->r.y0 - ((const FloatItem *)b)->r.y0;
    return (d > 0) - (d < 0);
}

static void process_page(fz_context *ctx, fz_document *doc, int page_no, bool is_cover) {
    fz_page *pg = NULL;
    fz_stext_page *st = NULL;
    LineVec raw = {0}, kept = {0};
    fz_var(pg);
    fz_var(st);
    RectVec imgs = {0};
    RegionVec regs = {0};
    fz_device *d = NULL;
    fz_var(d); fz_var(raw); fz_var(kept); fz_var(imgs); fz_var(regs);

    fz_try(ctx) {
        pg = fz_load_page(ctx, doc, page_no);
        fz_rect pr = fz_bound_page(ctx, pg);
        fz_stext_options opt = { .flags = FZ_STEXT_PRESERVE_IMAGES | FZ_STEXT_DEHYPHENATE | FZ_STEXT_MEDIABOX_CLIP, .scale = 1.0f };
        st = fz_new_stext_page_from_page(ctx, pg, &opt);

        rv_clear(&g_vlines);
        rv_clear(&g_hlines);
        rv_clear(&g_shades);

        for (fz_stext_block *b = st->first_block; b; b = b->next) {
            if (b->type == FZ_STEXT_BLOCK_TEXT) {
                for (fz_stext_line *sl = b->u.t.first_line; sl; sl = sl->next) {
                    if (g_scan) split_stext_words(ctx, &raw, sl);
                    else        split_stext_line(ctx, &raw, sl);
                }
            } else if (b->type == FZ_STEXT_BLOCK_IMAGE) {
                float iw = b->bbox.x1 - b->bbox.x0;
                float ih = b->bbox.y1 - b->bbox.y0;
                bool full_bg = (iw > pr.x1 * 0.88f && ih > pr.y1 * 0.88f);
                if (!full_bg && iw > 24.0f && ih > 24.0f) {
                    rv_push(&imgs, b->bbox);
                }
            }
        }

        /* Collect vector lines and light shaded rectangles */
        d = fz_new_device_of_size(ctx, sizeof *d);
        d->fill_path   = dev_fill_path;
        d->stroke_path = dev_stroke_path;
        fz_run_page(ctx, pg, d, fz_identity, NULL);
        fz_close_device(ctx, d);

        detect_regions(pr, &regs);

        /* Compute page body column bounds & median font size */
        float *x0s = malloc((raw.len + 1) * sizeof(float));
        float *x1s = malloc((raw.len + 1) * sizeof(float));
        float *szs = malloc((raw.len + 1) * sizeof(float));
        size_t nw = 0;
        if (!x0s || !x1s || !szs) { fprintf(stderr, "out of memory\n"); exit(1); }
        for (size_t i = 0; i < raw.len; i++) {
            float lw = raw.items[i].r.x1 - raw.items[i].r.x0;
            if (lw > pr.x1 * 0.30f) {
                x0s[nw] = raw.items[i].r.x0;
                x1s[nw] = raw.items[i].r.x1;
                szs[nw] = raw.items[i].size;
                nw++;
            }
        }
        float col_l = (g_doc_col_l >= 0) ? g_doc_col_l : pr.x1 * 0.08f;
        float col_r = (g_doc_col_r >= 0) ? g_doc_col_r : pr.x1 * 0.92f;
        float page_body = g_doc_body;
        if (nw >= 6) {
            qsort(x0s, nw, sizeof(float), cmp_float);
            qsort(x1s, nw, sizeof(float), cmp_float);
            qsort(szs, nw, sizeof(float), cmp_float);
            col_l = x0s[nw / 2];
            col_r = x1s[(nw * 3) / 4];
            page_body = szs[nw / 2];
        }
        free(x0s); free(x1s); free(szs);

        /* Filter out margin artifacts, standalone page numbers, and repeated headers/footers */
        StrBuf fp; sb_init(&fp);
        for (size_t i = 0; i < raw.len; i++) {
            Line *l = &raw.items[i];
            float cy = (l->r.y0 + l->r.y1) * 0.5f;
            float cx = (l->r.x0 + l->r.x1) * 0.5f;

            int in_reg = 0;
            for (size_t k = 0; k < regs.len; k++) {
                fz_rect rr = regs.items[k].r;
                if (cy >= rr.y0 - 2.0f && cy <= rr.y1 + 2.0f &&
                    cx >= rr.x0 - 2.0f && cx <= rr.x1 + 2.0f) {
                    in_reg = (int)k + 1;
                    break;
                }
            }

            bool in_table = (in_reg > 0 && regs.items[in_reg - 1].is_table);
            if (!in_table && !is_cover) {
                /* Drop text completely outside body margins */
                if (nw >= 6 && (l->r.x1 < col_l - 6.0f || l->r.x0 > col_r + 6.0f))
                    continue;
                /* Drop repeated running headers & footers */
                if (!g_cfg.keep_headers && (cy < pr.y1 * 0.12f || cy > pr.y1 * 0.88f)) {
                    normalize_header_fp(l->plain, &fp);
                    if ((cy < pr.y1 * 0.12f && hfp_is_repeated(&g_top_fp, fp.data, g_hf_threshold)) ||
                        (cy > pr.y1 * 0.88f && hfp_is_repeated(&g_bot_fp, fp.data, g_hf_threshold))) {
                        continue;
                    }
                }
                /* Drop standalone page numbers in top/bottom 10% or floating alone */
                if (l->size < 18.0f && is_only_digits_or_roman(l->plain) &&
                    (cy < pr.y1 * 0.10f || cy > pr.y1 * 0.90f)) {
                    continue;
                }
            }
            if (!in_table_at(&regs, in_reg)) {
                int low = 0;
                for (const char *c = l->plain; *c; c++) low += islower((unsigned char)*c) && !strchr("ivxl", *c);
                if (g_scan && !is_cover && cy < pr.y1 * 0.11f && low < 3) continue;   /* OCR-garbled running head */
                if (l->size < 18.0f && strlen(l->plain) <= 3 && is_only_digits_or_roman(l->plain) &&
                    isdigit((unsigned char)l->plain[0]) && l->r.x0 > pr.x1 * 0.6f)
                    continue;                                          /* page number in a contents list */
            }
            l->box = in_reg;
            lv_push(&kept, *l);
            l->html  = NULL;
            l->plain = NULL;
        }
        sb_free(&fp);

        /* Sort/merge fragments into readable lines */
        if (g_scan) {
            merge_scan_rows(&kept);
        } else {
            float xs[4];
            LineVec body_only = {0};
            for (size_t i = 0; i < kept.len; i++) {
                if (!(kept.items[i].box > 0 && regs.items[kept.items[i].box - 1].is_table)) {
                    Line cp = kept.items[i]; cp.html = cp.plain = NULL; lv_push(&body_only, cp);
                }
            }
            bool is_multi = find_column_starts(&body_only, 0, body_only.len, pr.x1, 8, xs) >= 2;
            lv_free(&body_only);
            merge_same_line(&kept, is_multi);
            if (is_multi) reorder_columns(&kept, pr.x1);
        }

        /* Collect tables & images as ordered float items */
        size_t n_floats = imgs.len + regs.len;
        FloatItem *floats = n_floats ? calloc(n_floats, sizeof(FloatItem)) : NULL;
        size_t nf = 0;
        if (n_floats && !floats) { fprintf(stderr, "out of memory\n"); exit(1); }
        for (size_t k = 0; k < imgs.len; k++) {
            floats[nf++] = (FloatItem){ .r = imgs.items[k], .kind = 0, .idx = (int)k, .used = false };
        }
        for (size_t k = 0; k < regs.len; k++) {
            if (regs.items[k].is_table) {
                floats[nf++] = (FloatItem){ .r = regs.items[k].r, .kind = 1, .idx = (int)k, .used = false };
            }
        }
        if (nf > 1) qsort(floats, nf, sizeof(FloatItem), cmp_float_item_y);

        /* Emit page content */
        bool in_foot = false;
        bool multi_col = false;
        for (size_t i = 0; i < kept.len; i++) {
            bool in_tbl = (kept.items[i].box > 0 && regs.items[kept.items[i].box - 1].is_table);
            if (!in_tbl && kept.items[i].col > 0) { multi_col = true; break; }
        }

        for (size_t i = 0; i < kept.len; i++) {
            Line *l = &kept.items[i];

            /* In single-column mode, place figures/tables inline at their vertical position */
            if (!multi_col) {
                for (size_t f = 0; f < nf; f++) {
                    if (!floats[f].used && floats[f].r.y0 <= l->r.y0 + 4.0f) {
                        floats[f].used = true;
                        if (floats[f].kind == 0) {
                            emit_figure(ctx, pg, pr, floats[f].r, "image");
                        } else {
                            int ridx = floats[f].idx;
                            if (!try_emit_html_table(&regs.items[ridx], &kept, ridx + 1)) {
                                fz_rect tr = regs.items[ridx].r;
                                if (nw >= 6) {
                                    tr.x0 = fminf(tr.x0, col_l);
                                    tr.x1 = fmaxf(tr.x1, col_r);
                                }
                                emit_figure(ctx, pg, pr, tr, "table");
                            }
                        }
                    }
                }
            }

            /* Skip raw lines belonging to a table region (already emitted as HTML/PNG table) */
            if (l->box > 0 && regs.items[l->box - 1].is_table) continue;
            l->box = (l->box > 0) ? 1 : 0;

            /* Footnote capture for both normal and scanned PDFs */
            if (!is_cover && l->r.y0 > pr.y1 * 0.72f && l->size < page_body * 0.87f && l->size > 5.0f) {
                in_foot = true;
            }
            if (in_foot && !is_cover && l->size < page_body * 0.90f) {
                sb_appendf(&g_notes, "<p>%s</p>\n", l->html);
                continue;
            }

            if (g_scan) {
                emit_scan_line(l, page_no, col_l, col_r, page_body);
            } else {
                emit_text_line(l, page_no, col_l, col_r, page_body);
            }
        }

        /* Emit remaining floats at bottom of page (and all multi-col floats cleanly at block end) */
        for (size_t f = 0; f < nf; f++) {
            if (!floats[f].used) {
                floats[f].used = true;
                if (floats[f].kind == 0) {
                    emit_figure(ctx, pg, pr, floats[f].r, "image");
                } else {
                    int ridx = floats[f].idx;
                    if (!try_emit_html_table(&regs.items[ridx], &kept, ridx + 1)) {
                        emit_figure(ctx, pg, pr, regs.items[ridx].r, "table");
                    }
                }
            }
        }
        free(floats);
    } fz_catch(ctx) {
        fprintf(stderr, "warning: page %d failed (%s), skipping\n", page_no + 1, fz_caught_message(ctx));
    }

    fz_drop_device(ctx, d);
    lv_free(&raw);
    lv_free(&kept);
    rv_free(&imgs);
    regv_free(&regs);
    if (st) fz_drop_stext_page(ctx, st);
    if (pg) fz_drop_page(ctx, pg);
}

/* Heuristic: only wrap page 1 as a <section class="cover"> if it looks like a real cover */
static bool detect_cover_page(fz_context *ctx, fz_document *doc, int page_no) {
    bool is_cov = false;
    fz_page *pg = NULL;
    fz_stext_page *st = NULL;
    fz_var(is_cov);
    fz_var(pg);
    fz_var(st);
    fz_try(ctx) {
        pg = fz_load_page(ctx, doc, page_no);
        fz_rect pr = fz_bound_page(ctx, pg);
        fz_stext_options opt = { .flags = FZ_STEXT_PRESERVE_IMAGES | FZ_STEXT_MEDIABOX_CLIP, .scale = 1.0f };
        st = fz_new_stext_page_from_page(ctx, pg, &opt);
        int words = 0;
        float max_sz = 0;
        bool has_big_img = false;
        for (fz_stext_block *b = st->first_block; b; b = b->next) {
            if (b->type == FZ_STEXT_BLOCK_IMAGE) {
                if ((b->bbox.x1 - b->bbox.x0) > pr.x1 * 0.4f && (b->bbox.y1 - b->bbox.y0) > pr.y1 * 0.3f)
                    has_big_img = true;
            } else if (b->type == FZ_STEXT_BLOCK_TEXT) {
                for (fz_stext_line *sl = b->u.t.first_line; sl; sl = sl->next) {
                    int in_w = 0;
                    for (fz_stext_char *ch = sl->first_char; ch; ch = ch->next) {
                        if (ch->c == ' ' || ch->c == '\t') in_w = 0;
                        else {
                            if (!in_w) { words++; in_w = 1; }
                            if (ch->size > max_sz) max_sz = ch->size;
                        }
                    }
                }
            }
        }
        is_cov = (words < 90 && (max_sz > g_doc_body * 1.45f || has_big_img));
    } fz_catch(ctx) {
        is_cov = false;
    }
    if (st) fz_drop_stext_page(ctx, st);
    if (pg) fz_drop_page(ctx, pg);
    return is_cov;
}

/* =========================================================================
 * EPUB-Grade Mobile-First Reader HTML/CSS/JS Shell
 * ========================================================================= */
static void write_header(void) {
    StrBuf esc_title, esc_author;
    sb_init(&esc_title); sb_init(&esc_author);
    sb_append_html_escaped_str(&esc_title, g_doc_title);
    sb_append_html_escaped_str(&esc_author, g_doc_author);

    fprintf(g_out,
        "<!doctype html>\n"
        "<html lang=\"en\" data-theme=\"paper\" data-font=\"serif\" data-align=\"justify\" data-mode=\"scroll\">\n"
        "<head>\n"
        "<meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">\n"
        "<title>%s</title>\n"
        "<style>\n"
        ":root{\n"
        "  --bg:#fbf7ee;--surface:#f3ede0;--fg:#23201b;--muted:#6d6558;--border:#dfd7c6;--accent:#8a5a2b;\n"
        "  --fz:clamp(16px,2.2vw,19px);--lh:1.68;--mw:38em;--pad:clamp(1.1rem,4.5vw,2.4rem);\n"
        "  --ff:Charter,'Bitstream Charter',Georgia,'Iowan Old Style',serif;\n"
        "  --indent:1.45em;\n"
        "  --safe-t:env(safe-area-inset-top,0px);--safe-b:env(safe-area-inset-bottom,0px);\n"
        "}\n"
        "[data-theme=light]{--bg:#ffffff;--surface:#f5f6f8;--fg:#1c1e21;--muted:#606770;--border:#e2e5ea;--accent:#2563eb}\n"
        "[data-theme=sepia]{--bg:#f4ecd8;--surface:#e9dec2;--fg:#3a2f23;--muted:#75634d;--border:#d4c6a5;--accent:#7c4d1e}\n"
        "[data-theme=dark]{--bg:#181715;--surface:#23211e;--fg:#ddd8cd;--muted:#9b9385;--border:#34302a;--accent:#d4a36a}\n"
        "[data-theme=amoled]{--bg:#000000;--surface:#121212;--fg:#cfcac0;--muted:#8a857b;--border:#262626;--accent:#c9975b}\n"
        "[data-font=sans]{--ff:system-ui,-apple-system,'Segoe UI',Roboto,'Noto Sans',sans-serif}\n"
        "[data-font=mono]{--ff:ui-monospace,'SFMono-Regular',Menlo,Consolas,monospace}\n"
        "[data-align=left] p{text-align:left;hyphens:none}\n"
        "[data-indent=off] p{text-indent:0;margin-top:.75em}\n"
        "*{box-sizing:border-box}\n"
        "html{background:var(--bg);color:var(--fg);-webkit-text-size-adjust:100%%;scroll-behavior:smooth}\n"
        "body{margin:0;background:var(--bg);color:var(--fg);font:400 var(--fz)/var(--lh) var(--ff);overflow-x:hidden;overflow-wrap:break-word;transition:background .2s,color .2s}\n"
        "/* Progress bar */\n"
        "#prog{position:fixed;top:0;left:0;height:2.5px;width:0;background:var(--accent);z-index:60;transition:width .08s linear}\n"
        "/* Minimal auto-hide top & bottom bars */\n"
        ".chrome{position:fixed;left:0;right:0;z-index:50;background:color-mix(in srgb,var(--surface) 92%%,transparent);backdrop-filter:blur(10px);-webkit-backdrop-filter:blur(10px);border-color:var(--border);transition:transform .22s ease,opacity .22s ease}\n"
        ".chrome-hide .chrome-top{transform:translateY(-110%%);opacity:0;pointer-events:none}\n"
        ".chrome-hide .chrome-bot{transform:translateY(110%%);opacity:0;pointer-events:none}\n"
        ".chrome-top{top:0;display:flex;align-items:center;gap:6px;padding:calc(6px + var(--safe-t)) 10px 6px;border-bottom:1px solid var(--border)}\n"
        ".chrome-bot{bottom:0;display:flex;align-items:center;justify-content:space-between;gap:8px;padding:6px 14px calc(6px + var(--safe-b));border-top:1px solid var(--border);font:500 12px/1.2 system-ui,sans-serif;color:var(--muted)}\n"
        ".icon-btn{background:transparent;border:1px solid transparent;color:var(--fg);border-radius:8px;padding:6px 9px;font:600 14px/1 system-ui,sans-serif;cursor:pointer;display:inline-flex;align-items:center;gap:4px}\n"
        ".icon-btn:hover,.icon-btn:active{background:var(--border)}\n"
        "#hdr-title{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;font:600 13px/1.2 system-ui,sans-serif;color:var(--fg);text-align:center}\n"
        "/* Main reading column */\n"
        "main{max-width:var(--mw);margin:0 auto;padding:calc(3.8rem + var(--safe-t)) var(--pad) calc(4.2rem + var(--safe-b))}\n"
        "/* Paged mode (horizontal swipe/tap like Kindle/Apple Books) */\n"
        "html[data-mode=paged] body{overflow:hidden;height:100dvh}\n"
        "html[data-mode=paged] #viewport{height:100dvh;overflow:hidden;position:relative}\n"
        "html[data-mode=paged] main{max-width:none;height:100%%;margin:0;padding:calc(3.2rem + var(--safe-t)) var(--pad) calc(2.8rem + var(--safe-b));column-width:calc(min(100vw,var(--mw)) - 2 * var(--pad));column-gap:calc(2 * var(--pad));column-fill:auto;transition:transform .25s ease-out}\n"
        "/* Typography */\n"
        "h1,h2,h3,h4{line-height:1.28;text-wrap:balance;font-weight:700;color:var(--fg);scroll-margin-top:4rem;break-after:avoid}\n"
        "h1{text-align:center;font-size:1.58em;margin:2.6em 0 1.2em;letter-spacing:-.01em}\n"
        "h1::after{content:'';display:block;width:2.6em;margin:.6em auto 0;border-top:2px solid var(--accent);opacity:.65}\n"
        "h2{font-size:1.24em;margin:2em 0 .65em;letter-spacing:-.005em}\n"
        "h3{font-size:1.06em;margin:1.5em 0 .45em}\n"
        "h4{font-size:.98em;margin:1.2em 0 .35em;color:var(--muted)}\n"
        "p{margin:0;text-align:justify;hyphens:auto;-webkit-hyphens:auto;text-indent:var(--indent)}\n"
        "p.first,h1+p,h2+p,h3+p,h4+p,blockquote+p,figure+p,ul+p,ol+p,aside+p,pre+p,.tbl-wrap+p{text-indent:0}\n"
        "ul,ol{margin:.6em 0 .85em;padding-left:1.5em}\n"
        "li{margin:.32em 0;text-align:left;hyphens:auto}\n"
        "blockquote{margin:1em 0;padding:.15em 0 .15em 1.05em;border-left:3px solid var(--accent);color:var(--muted);font-style:italic}\n"
        "blockquote p{text-indent:0;text-align:left}\n"
        "aside.callout{margin:1.2em 0;padding:.85em 1.05em;background:var(--surface);border-left:3.5px solid var(--accent);border-radius:0 8px 8px 0}\n"
        "aside.callout p{text-indent:0;text-align:left;font-size:.95em}\n"
        "pre{margin:1em 0;padding:.85em 1em;background:var(--surface);border:1px solid var(--border);border-radius:8px;overflow-x:auto;font:400 .84em/1.5 ui-monospace,Menlo,Consolas,monospace}\n"
        "code{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:.88em}\n"
        "sup,sub{font-size:.7em;line-height:0;position:relative;vertical-align:baseline}\n"
        "sup{top:-.42em}sub{bottom:-.2em}\n"
        "/* Cover */\n"
        ".cover{text-align:center;min-height:70vh;display:flex;flex-direction:column;justify-content:center;padding:2em 0;break-after:page}\n"
        ".cover h1{font-size:1.9em;margin:.3em 0}\n"
        ".cover p{text-align:center;text-indent:0;margin:.4em 0;color:var(--muted)}\n"
        "/* Figures & Tables */\n"
        "figure.fig{margin:1.3em 0;text-align:center;break-inside:avoid}\n"
        "figure.fig img{max-width:100%%;height:auto;border-radius:6px;background:#fff;padding:4px;border:1px solid var(--border);cursor:zoom-in;display:block;margin:0 auto}\n"
        "figure.fig figcaption{margin-top:.35em;font:400 .76em/1.3 system-ui,sans-serif;color:var(--muted)}\n"
        ".fig-btn{display:block;width:100%%;padding:.75em;margin:1em 0;border:1px solid var(--border);border-radius:8px;background:var(--surface);color:var(--fg);font:500 .88em system-ui,sans-serif;cursor:pointer}\n"
        ".tbl-wrap{margin:1.2em 0;overflow-x:auto;-webkit-overflow-scrolling:touch;border:1px solid var(--border);border-radius:8px;break-inside:avoid}\n"
        "table{width:100%%;border-collapse:collapse;font:400 .86em/1.45 system-ui,sans-serif}\n"
        "th,td{padding:7px 10px;border-bottom:1px solid var(--border);text-align:left;vertical-align:top}\n"
        "th{background:var(--surface);font-weight:600;color:var(--fg)}\n"
        "tr:last-child td{border-bottom:none}\n"
        "/* Footnotes */\n"
        ".footnotes{margin-top:2.2em;padding-top:.8em;border-top:1px solid var(--border);font-size:.86em;color:var(--muted)}\n"
        ".footnotes h3{margin:0 0 .5em;font-size:.95em;color:var(--fg)}\n"
        ".footnotes p{text-indent:0;margin:.3em 0;text-align:left}\n"
        "/* Drawers (TOC, Settings, Search) */\n"
        ".drawer{position:fixed;inset:0;z-index:80;background:rgba(0,0,0,.45);opacity:0;pointer-events:none;transition:opacity .2s}\n"
        ".drawer.open{opacity:1;pointer-events:auto}\n"
        ".sheet{position:absolute;background:var(--surface);color:var(--fg);padding:16px 16px calc(18px + var(--safe-b));overflow-y:auto;font:400 14px/1.4 system-ui,sans-serif;box-shadow:0 12px 40px rgba(0,0,0,.35)}\n"
        "#toc-drawer .sheet{top:0;bottom:0;left:0;width:min(320px,84vw);padding-top:calc(16px + var(--safe-t))}\n"
        "#set-drawer .sheet{left:0;right:0;bottom:0;max-height:76vh;border-radius:16px 16px 0 0;max-width:520px;margin:0 auto}\n"
        "#srch-drawer .sheet{top:0;left:0;right:0;max-height:72vh;border-radius:0 0 16px 16px;max-width:560px;margin:0 auto;padding-top:calc(14px + var(--safe-t))}\n"
        ".sheet h3{margin:0 0 12px;font-size:15px;display:flex;justify-content:space-between;align-items:center}\n"
        ".toc-list{list-style:none;margin:0;padding:0}\n"
        ".toc-list a{display:block;padding:8px 6px;color:var(--fg);text-decoration:none;border-radius:6px;border-bottom:1px solid var(--border);font-size:13.5px}\n"
        ".toc-list a:hover,.toc-list a.active{background:var(--border);color:var(--accent);font-weight:600}\n"
        ".toc-l2{padding-left:18px !important}.toc-l3,.toc-l4{padding-left:32px !important;font-size:12.5px !important;color:var(--muted) !important}\n"
        ".set-row{display:flex;align-items:center;justify-content:space-between;gap:10px;padding:10px 0;border-bottom:1px solid var(--border)}\n"
        ".set-row:last-child{border-bottom:none}\n"
        ".seg{display:flex;gap:4px;flex-wrap:wrap}\n"
        ".seg button{border:1px solid var(--border);background:var(--bg);color:var(--fg);padding:6px 10px;border-radius:8px;font:500 12.5px system-ui,sans-serif;cursor:pointer}\n"
        ".seg button.on{border-color:var(--accent);background:var(--accent);color:#fff}\n"
        "#srch-input{width:100%%;padding:10px 12px;border:1px solid var(--border);border-radius:8px;background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif;margin-bottom:10px}\n"
        ".srch-hit{padding:8px 6px;border-bottom:1px solid var(--border);cursor:pointer;font-size:13px}\n"
        ".srch-hit:hover{background:var(--border)}\n"
        "mark{background:#fde68a;color:#111;border-radius:2px;padding:0 1px}\n"
        "/* Lightbox */\n"
        "dialog{width:100vw;height:100dvh;max-width:none;max-height:none;border:0;padding:0;background:rgba(0,0,0,.95);overflow:auto}\n"
        "dialog img{display:block;max-width:100%%;max-height:100dvh;margin:auto;background:#fff;cursor:zoom-in;transition:width .2s}\n"
        "dialog img.zoom{max-width:none;max-height:none;width:220%%;cursor:zoom-out}\n"
        "dialog .x{position:fixed;top:calc(10px + var(--safe-t));right:12px;width:36px;height:36px;border-radius:50%%;border:0;background:rgba(255,255,255,.2);color:#fff;font-size:20px;cursor:pointer;z-index:2}\n"
        "@media(max-width:480px){:root{--pad:1.05rem}h1{font-size:1.42em}}\n"
        "</style>\n"
        "</head>\n"
        "<body>\n"
        "<div id=\"prog\"></div>\n"
        "<header class=\"chrome chrome-top\">\n"
        "  <button class=\"icon-btn\" onclick=\"toggleDrawer('toc-drawer')\" aria-label=\"Contents\">&#9776;</button>\n"
        "  <div id=\"hdr-title\" title=\"%s\">%s</div>\n"
        "  <button class=\"icon-btn\" onclick=\"toggleDrawer('srch-drawer',true)\" aria-label=\"Search\">&#128269;</button>\n"
        "  <button class=\"icon-btn\" onclick=\"toggleDrawer('set-drawer')\" aria-label=\"Appearance\">Aa</button>\n"
        "</header>\n"
        "<footer class=\"chrome chrome-bot\">\n"
        "  <span id=\"stat-chap\">%s</span>\n"
        "  <span id=\"stat-pct\">0%%</span>\n"
        "</footer>\n"
        "<div id=\"toc-drawer\" class=\"drawer\" onclick=\"if(event.target===this)toggleDrawer('toc-drawer')\"><div class=\"sheet\"><h3>Contents <button class=\"icon-btn\" onclick=\"toggleDrawer('toc-drawer')\">&#10005;</button></h3><ul class=\"toc-list\" id=\"toc-list\"></ul></div></div>\n"
        "<div id=\"srch-drawer\" class=\"drawer\" onclick=\"if(event.target===this)toggleDrawer('srch-drawer')\"><div class=\"sheet\"><h3>Search <button class=\"icon-btn\" onclick=\"toggleDrawer('srch-drawer')\">&#10005;</button></h3><input id=\"srch-input\" type=\"search\" placeholder=\"Find word or phrase...\" oninput=\"runSearch(this.value)\"><div id=\"srch-res\"></div></div></div>\n"
        "<div id=\"set-drawer\" class=\"drawer\" onclick=\"if(event.target===this)toggleDrawer('set-drawer')\"><div class=\"sheet\">\n"
        "  <h3>Reading Settings <button class=\"icon-btn\" onclick=\"toggleDrawer('set-drawer')\">&#10005;</button></h3>\n"
        "  <div class=\"set-row\"><span>Theme</span><div class=\"seg\" data-k=\"theme\"><button data-v=\"paper\">Paper</button><button data-v=\"light\">Light</button><button data-v=\"sepia\">Sepia</button><button data-v=\"dark\">Dark</button><button data-v=\"amoled\">Night</button></div></div>\n"
        "  <div class=\"set-row\"><span>Font</span><div class=\"seg\" data-k=\"font\"><button data-v=\"serif\">Serif</button><button data-v=\"sans\">Sans</button><button data-v=\"mono\">Mono</button></div></div>\n"
        "  <div class=\"set-row\"><span>Size</span><div class=\"seg\"><button onclick=\"step('fz',-1)\">A&minus;</button><span id=\"fz-val\" style=\"padding:6px 8px;min-width:44px;text-align:center\">18px</span><button onclick=\"step('fz',1)\">A+</button></div></div>\n"
        "  <div class=\"set-row\"><span>Spacing</span><div class=\"seg\" data-k=\"lh\"><button data-v=\"1.45\">Tight</button><button data-v=\"1.68\">Book</button><button data-v=\"1.92\">Airy</button></div></div>\n"
        "  <div class=\"set-row\"><span>Align</span><div class=\"seg\" data-k=\"align\"><button data-v=\"justify\">Justify</button><button data-v=\"left\">Left</button></div></div>\n"
        "  <div class=\"set-row\"><span>Indent</span><div class=\"seg\" data-k=\"indent\"><button data-v=\"on\">Book</button><button data-v=\"off\">Block</button></div></div>\n"
        "  <div class=\"set-row\"><span>Mode</span><div class=\"seg\" data-k=\"mode\"><button data-v=\"scroll\">Scroll</button><button data-v=\"paged\">Paged</button></div></div>\n"
        "</div></div>\n"
        "<dialog id=\"lightbox\" onclick=\"if(event.target===this)this.close()\"><button class=\"x\" onclick=\"lightbox.close()\">&#10005;</button><div id=\"lb-c\"></div></dialog>\n"
        "<div id=\"viewport\"><main id=\"book\">\n",
        esc_title.data ? esc_title.data : "Book",
        esc_title.data ? esc_title.data : "Book",
        esc_title.data ? esc_title.data : "Book",
        esc_author.data && *esc_author.data ? esc_author.data : ""
    );

    sb_free(&esc_title);
    sb_free(&esc_author);
}

static void write_footer(void) {
    fputs(
        "</main></div>\n"
        "<script>\n"
        "(function(){\n"
        "  const H=document.documentElement,B=document.body,M=document.getElementById('book');\n"
        "  const K='reflow:'+document.title.slice(0,64);\n"
        "  const def={theme:matchMedia('(prefers-color-scheme:dark)').matches?'dark':'paper',font:'serif',fz:window.innerWidth<480?17:18,lh:'1.68',align:window.innerWidth<480?'left':'justify',indent:'on',mode:'scroll',pos:0};\n"
        "  let P=Object.assign({},def,load());\n"
        "  function load(){try{return JSON.parse(localStorage.getItem(K)||'{}')}catch(e){return {}}}\n"
        "  function save(){try{localStorage.setItem(K,JSON.stringify(P))}catch(e){}}\n"
        "  let pageIdx=0,totalPages=1,saveT=null,lastY=0;\n"
        "  function apply(){\n"
        "    H.dataset.theme=P.theme;H.dataset.font=P.font;H.dataset.align=P.align;H.dataset.indent=P.indent;H.dataset.mode=P.mode;\n"
        "    H.style.setProperty('--fz',P.fz+'px');H.style.setProperty('--lh',P.lh);\n"
        "    const fv=document.getElementById('fz-val');if(fv)fv.textContent=P.fz+'px';\n"
        "    document.querySelectorAll('.seg[data-k]').forEach(g=>g.querySelectorAll('button').forEach(b=>b.classList.toggle('on',String(P[g.dataset.k])===b.dataset.v)));\n"
        "    save();\n"
        "    if(P.mode==='paged'){requestAnimationFrame(layoutPages);}else{M.style.transform='';updateProgress();}\n"
        "  }\n"
        "  window.step=function(k,d){if(k==='fz'){P.fz=Math.min(30,Math.max(13,P.fz+d));apply();}};\n"
        "  document.querySelectorAll('.seg[data-k] button').forEach(b=>b.onclick=()=>{P[b.parentElement.dataset.k]=b.dataset.v;apply();});\n"
        "  window.toggleDrawer=function(id,focus){\n"
        "    const el=document.getElementById(id),open=el.classList.toggle('open');\n"
        "    document.querySelectorAll('.drawer').forEach(d=>{if(d.id!==id)d.classList.remove('open');});\n"
        "    if(open&&focus)setTimeout(()=>document.getElementById('srch-input')?.focus(),60);\n"
        "  };\n"
        "  window.zoomImg=function(img){const lb=document.getElementById('lightbox'),c=document.getElementById('lb-c');const clone=img.cloneNode(true);clone.onclick=e=>{e.stopPropagation();clone.classList.toggle('zoom');};c.replaceChildren(clone);lb.showModal();};\n"
        "  window.openFig=function(btn){const lb=document.getElementById('lightbox'),c=document.getElementById('lb-c');const node=btn.nextElementSibling.content.cloneNode(true);const im=node.querySelector('img');if(im)im.onclick=e=>{e.stopPropagation();im.classList.toggle('zoom');};c.replaceChildren(node);lb.showModal();};\n"
        "  /* Build TOC */\n"
        "  const tocs=[...document.querySelectorAll('[data-toc]')],tl=document.getElementById('toc-list');\n"
        "  if(!tocs.length){tl.innerHTML='<li style=\"color:var(--muted);padding:8px\">No headings detected</li>';}\n"
        "  tocs.forEach(h=>{\n"
        "    const a=document.createElement('a');a.href='#'+h.id;a.textContent=h.textContent;\n"
        "    const lv=h.dataset.lvl||'1';a.className='toc-l'+lv;\n"
        "    a.onclick=e=>{e.preventDefault();toggleDrawer('toc-drawer');h.scrollIntoView({behavior:'smooth'});};\n"
        "    const li=document.createElement('li');li.appendChild(a);tl.appendChild(li);\n"
        "  });\n"
        "  /* Progress & active chapter */\n"
        "  function updateProgress(){\n"
        "    let pct=0;\n"
        "    if(P.mode==='paged'){pct=totalPages>1?pageIdx/(totalPages-1):1;}\n"
        "    else{const max=Math.max(1,document.documentElement.scrollHeight-window.innerHeight);pct=Math.min(1,Math.max(0,window.scrollY/max));}\n"
        "    document.getElementById('prog').style.width=(pct*100).toFixed(1)+'%';\n"
        "    document.getElementById('stat-pct').textContent=P.mode==='paged'?`${pageIdx+1}/${totalPages} (${Math.round(pct*100)}%)`:`${Math.round(pct*100)}%`;\n"
        "    let cur='';for(const h of tocs){if(h.getBoundingClientRect().top<=window.innerHeight*0.25)cur=h.textContent;else break;}\n"
        "    if(cur)document.getElementById('stat-chap').textContent=cur;\n"
        "    clearTimeout(saveT);saveT=setTimeout(()=>{P.pos=pct;save();},250);\n"
        "  }\n"
        "  /* Paged mode layout */\n"
        "  function layoutPages(){\n"
        "    if(P.mode!=='paged')return;\n"
        "    M.style.transform='';const vw=window.innerWidth;\n"
        "    totalPages=Math.max(1,Math.ceil(M.scrollWidth/vw));\n"
        "    pageIdx=Math.min(totalPages-1,Math.max(0,Math.round((P.pos||0)*(totalPages-1))));\n"
        "    M.style.transform=`translateX(-${pageIdx*vw}px)`;updateProgress();\n"
        "  }\n"
        "  function turnPage(d){if(P.mode!=='paged')return;pageIdx=Math.min(totalPages-1,Math.max(0,pageIdx+d));M.style.transform=`translateX(-${pageIdx*window.innerWidth}px)`;updateProgress();}\n"
        "  window.addEventListener('scroll',()=>{\n"
        "    if(P.mode==='paged')return;\n"
        "    const y=window.scrollY;if(y>lastY+18&&y>100)B.classList.add('chrome-hide');else if(y<lastY-12||y<60)B.classList.remove('chrome-hide');lastY=y;\n"
        "    updateProgress();\n"
        "  },{passive:true});\n"
        "  window.addEventListener('resize',()=>{if(P.mode==='paged')layoutPages();});\n"
        "  /* Tap zones & swipe */\n"
        "  let tx=0;\n"
        "  M.addEventListener('touchstart',e=>{tx=e.touches[0].clientX;},{passive:true});\n"
        "  M.addEventListener('touchend',e=>{const dx=e.changedTouches[0].clientX-tx;if(P.mode==='paged'&&Math.abs(dx)>45){turnPage(dx<0?1:-1);}},{passive:true});\n"
        "  M.addEventListener('click',e=>{\n"
        "    if(e.target.closest('a,button,img,table,.tbl-wrap'))return;\n"
        "    if(P.mode==='paged'){const r=e.clientX/window.innerWidth;if(r<0.28)turnPage(-1);else if(r>0.72)turnPage(1);else B.classList.toggle('chrome-hide');}\n"
        "    else if(window.getSelection().toString()===''){B.classList.toggle('chrome-hide');}\n"
        "  });\n"
        "  document.addEventListener('keydown',e=>{\n"
        "    if(e.key==='Escape'){document.querySelectorAll('.drawer.open').forEach(d=>d.classList.remove('open'));}\n"
        "    if(P.mode==='paged'){if(e.key==='ArrowRight'||e.key===' ')turnPage(1);if(e.key==='ArrowLeft')turnPage(-1);}\n"
        "  });\n"
        "  /* In-book search */\n"
        "  window.runSearch=function(q){\n"
        "    const out=document.getElementById('srch-res');out.innerHTML='';q=q.trim();if(q.length<2)return;\n"
        "    const re=new RegExp(q.replace(/[.*+?^${}()|[\\]\\\\]/g,'\\\\$&'),'i');\n"
        "    const blocks=[...M.querySelectorAll('p,h1,h2,h3,h4,li,td,th')];let hits=0;\n"
        "    for(const el of blocks){const t=el.textContent,m=t.match(re);if(!m)continue;\n"
        "      const s=Math.max(0,m.index-36),sn=t.slice(s,m.index+m[0].length+48);\n"
        "      const div=document.createElement('div');div.className='srch-hit';\n"
        "      const i=m.index-s,k=document.createElement('mark');k.textContent=m[0];div.append((s>0?'…':'')+sn.slice(0,i),k,sn.slice(i+m[0].length)+'…');\n"
        "      div.onclick=()=>{toggleDrawer('srch-drawer');el.scrollIntoView({behavior:'smooth',block:'center'});el.style.outline='2px solid var(--accent)';setTimeout(()=>el.style.outline='',1500);};\n"
        "      out.appendChild(div);if(++hits>=40)break;}\n"
        "    if(!hits)out.innerHTML='<div style=\"color:var(--muted);padding:8px\">No matches found</div>';\n"
        "  };\n"
        "  apply();\n"
        "  if(P.mode==='scroll'&&P.pos>0.01){setTimeout(()=>{const max=Math.max(0,document.documentElement.scrollHeight-window.innerHeight);window.scrollTo(0,P.pos*max);updateProgress();},80);}\n"
        "})();\n"
        "</script>\n</body>\n</html>\n",
        g_out
    );
}

/* =========================================================================
 * CLI Entry Point
 * ========================================================================= */
static void usage(const char *prog) {
    fprintf(stderr,
        "usage: %s in.pdf out.html [options]\n"
        "  --hide-figures       Hide images/tables behind tap-to-reveal buttons\n"
        "  --scan               Force OCR/scanned-PDF mode\n"
        "  --no-scan            Disable OCR/scanned-PDF mode\n"
        "  --keep-headers       Keep repeated running headers/footers\n"
        "  --title TEXT         Override ebook title\n"
        "  --max-img-width PX   Max width of rendered figures (default: 1200)\n"
        "  --pages A-B          1-based inclusive page range\n",
        prog);
}

int main(int argc, char **argv) {
    if (argc < 3) { usage(argv[0]); return 2; }
    const char *in_path = argv[1];
    const char *out_path = argv[2];

    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--hide-figures"))      g_cfg.hide_figures = true;
        else if (!strcmp(argv[i], "--scan"))         g_cfg.force_scan = 1;
        else if (!strcmp(argv[i], "--no-scan"))      g_cfg.force_scan = 0;
        else if (!strcmp(argv[i], "--keep-headers")) g_cfg.keep_headers = true;
        else if (!strcmp(argv[i], "--title") && i + 1 < argc) g_cfg.title_override = argv[++i];
        else if (!strcmp(argv[i], "--max-img-width") && i + 1 < argc) {
            g_cfg.max_img_width = atoi(argv[++i]);
            if (g_cfg.max_img_width < 320) g_cfg.max_img_width = 320;
        } else if (!strcmp(argv[i], "--pages") && i + 1 < argc) {
            int a = 0, b = 0;
            if (sscanf(argv[++i], "%d-%d", &a, &b) == 2 && a >= 1 && b >= a) {
                g_cfg.page_from = a;
                g_cfg.page_to   = b;
            }
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    sb_init(&g_para);
    sb_init(&g_notes);

    fz_context *ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
    if (!ctx) { fprintf(stderr, "failed to create MuPDF context\n"); return 1; }

    g_out = fopen(out_path, "wb");
    if (!g_out) {
        fprintf(stderr, "cannot open output: %s\n", out_path);
        fz_drop_context(ctx);
        return 1;
    }

    int rc = 0;
    fz_document *doc = NULL;
    fz_var(doc); fz_var(rc);
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        doc = fz_open_document(ctx, in_path);
        g_page_count = fz_count_pages(ctx, doc);

        int p_start = g_cfg.page_from ? g_cfg.page_from - 1 : 0;
        int p_end   = g_cfg.page_to   ? g_cfg.page_to       : g_page_count;
        if (p_start < 0) p_start = 0;
        if (p_end > g_page_count) p_end = g_page_count;

        pass1_analyze(ctx, doc, p_start, p_end);
        write_header();

        for (int p = p_start; p < p_end; p++) {
            bool is_cov = (p == 0 && p_start == 0) ? detect_cover_page(ctx, doc, p) : false;
            if (is_cov) fputs("<section class=\"cover\">\n", g_out);
            process_page(ctx, doc, p, is_cov);
            if (is_cov) { flush_para(); close_list(); fputs("</section>\n", g_out); }
        }

        flush_para();
        close_list();
        flush_endnotes();
        write_footer();
    } fz_always(ctx) {
        fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        fprintf(stderr, "error: %s\n", fz_caught_message(ctx));
        rc = 1;
    }

    if (ferror(g_out)) rc = 1;
    if (fclose(g_out)) rc = 1;
    rv_free(&g_vlines);
    rv_free(&g_hlines);
    rv_free(&g_shades);
    hfp_free(&g_top_fp);
    hfp_free(&g_bot_fp);
    ov_free(&g_outline);
    sb_free(&g_para);
    sb_free(&g_notes);
    fz_drop_context(ctx);
    return rc;
}