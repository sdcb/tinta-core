#include "mermaid_ext.h"
#include "tinta_core.h"

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXT_MAX_ITEMS 256
#define EXT_MAX_PRIMS 2048
#define EXT_PI 3.14159265f

typedef struct View {
    const char *data;
    size_t len;
} View;

typedef struct ExtBuilder {
    TintaVec prims;
    char *error;
    bool failed;
    TintaMermaidMeasureFn measure;
    void *measure_ctx;
    float scale;
} ExtBuilder;

static float maxf(float a, float b) { return a > b ? a : b; }
static float minf(float a, float b) { return a < b ? a : b; }
static bool is_space(char c) { return isspace((unsigned char)c) != 0; }
static char lower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static View view_make(const char *data, size_t len) {
    View value;
    value.data = data ? data : "";
    value.len = data ? len : 0;
    return value;
}

static View view_text(const char *text) {
    return view_make(text, text ? strlen(text) : 0);
}

static View trim_view(View value) {
    while (value.len && is_space(value.data[0])) {
        value.data++;
        value.len--;
    }
    while (value.len && is_space(value.data[value.len - 1])) value.len--;
    return value;
}

static bool view_eq(View left, View right) {
    return left.len == right.len &&
           (left.len == 0 || memcmp(left.data, right.data, left.len) == 0);
}

static bool view_eq_text(View value, const char *text) {
    return view_eq(value, view_text(text));
}

static size_t find_char(View value, char needle, size_t position) {
    size_t i;
    for (i = position; i < value.len; i++) {
        if (value.data[i] == needle) return i;
    }
    return SIZE_MAX;
}

static size_t find_text(View value, const char *text, size_t position) {
    size_t length = strlen(text);
    size_t i;
    if (length == 0) return position <= value.len ? position : SIZE_MAX;
    if (position > value.len || length > value.len - position) return SIZE_MAX;
    for (i = position; i + length <= value.len; i++) {
        if (memcmp(value.data + i, text, length) == 0) return i;
    }
    return SIZE_MAX;
}

static size_t rfind_char(View value, char needle) {
    size_t i;
    if (value.len == 0) return SIZE_MAX;
    for (i = value.len; i-- > 0;) {
        if (value.data[i] == needle) return i;
    }
    return SIZE_MAX;
}

static View view_substr(View value, size_t start, size_t count) {
    if (start > value.len) start = value.len;
    if (count > value.len - start) count = value.len - start;
    return view_make(value.data + start, count);
}

static View view_after(View value, size_t start) {
    return view_substr(value, start, value.len);
}

static char *dup_view(View value) {
    return tinta_str8_dup(value.data, value.len);
}

static char *dup_cstr(const char *text) {
    return tinta_str8_dup(text ? text : "", text ? strlen(text) : 0);
}

static bool starts_with_word(View line, const char *word, View *rest) {
    size_t word_len = strlen(word);
    size_t i;
    View remainder;
    if (line.len < word_len) return false;
    for (i = 0; i < word_len; i++) {
        if (lower_ascii(line.data[i]) != lower_ascii(word[i])) return false;
    }
    if (line.len > word_len) {
        char next = line.data[word_len];
        if (!is_space(next) && next != ':') return false;
    }
    if (rest) {
        remainder = view_after(line, word_len);
        if (remainder.len && remainder.data[0] == ':') {
            remainder.data++;
            remainder.len--;
        }
        *rest = trim_view(remainder);
    }
    return true;
}

static bool collect_diagram_lines(const char *source, size_t length,
                                  TintaVec *lines) {
    size_t position = 0;
    if (!tinta_vec_init(lines, sizeof(View))) return false;
    if (!source) {
        length = 0;
        source = "";
    }
    while (position <= length) {
        size_t newline = position;
        View line;
        while (newline < length && source[newline] != '\n') newline++;
        line = trim_view(view_make(source + position, newline - position));
        if (line.len && !(line.len >= 2 && line.data[0] == '%' &&
                          line.data[1] == '%')) {
            if (!tinta_vec_push(lines, &line)) {
                tinta_vec_destroy(lines);
                return false;
            }
        }
        if (newline == length) break;
        position = newline + 1;
    }
    return true;
}

static char *clean_label(View raw) {
    TintaStr8 result;
    TintaStr8 trimmed;
    size_t i;
    size_t start;
    static const struct {
        const char *name;
        char replacement;
    } entities[] = {
        {"&amp;", '&'}, {"&lt;", '<'},   {"&gt;", '>'},
        {"&quot;", '"'}, {"&#39;", '\''}, {"&nbsp;", ' '}
    };
    if (!tinta_str8_init(&result) || !tinta_str8_init(&trimmed)) {
        tinta_str8_destroy(&result);
        tinta_str8_destroy(&trimmed);
        return NULL;
    }
    for (i = 0; i < raw.len;) {
        if (raw.data[i] == '<') {
            size_t close = find_char(raw, '>', i);
            if (close != SIZE_MAX && close - i <= 6) {
                char tag[8];
                size_t t;
                size_t out = 0;
                for (t = i + 1; t < close && out + 1 < sizeof(tag); t++) {
                    char c = raw.data[t];
                    if (c == '/' || c == ' ') continue;
                    tag[out++] = lower_ascii(c);
                }
                tag[out] = 0;
                if (strcmp(tag, "br") == 0) {
                    if (!tinta_str8_append_char(&result, '\n')) goto fail;
                    i = close + 1;
                    continue;
                }
            }
        }
        if (raw.data[i] == '&') {
            size_t e;
            bool matched = false;
            for (e = 0; e < sizeof(entities) / sizeof(entities[0]); e++) {
                size_t n = strlen(entities[e].name);
                if (raw.len - i >= n &&
                    memcmp(raw.data + i, entities[e].name, n) == 0) {
                    if (!tinta_str8_append_char(&result, entities[e].replacement))
                        goto fail;
                    i += n;
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }
        if (!tinta_str8_append_char(&result, raw.data[i])) goto fail;
        i++;
    }
    start = 0;
    while (start <= result.len) {
        size_t end = start;
        View line;
        while (end < result.len && result.data[end] != '\n') end++;
        line = trim_view(view_make(result.data + start, end - start));
        if (trimmed.len && !tinta_str8_append_char(&trimmed, '\n')) goto fail;
        if (!tinta_str8_append(&trimmed, line.data, line.len)) goto fail;
        if (end == result.len) break;
        start = end + 1;
    }
    tinta_str8_destroy(&result);
    return trimmed.data;
fail:
    tinta_str8_destroy(&result);
    tinta_str8_destroy(&trimmed);
    return NULL;
}

static TintaMermaidTextStyle style_make(float scale, bool bold, bool italic,
                                        bool mono) {
    TintaMermaidTextStyle style;
    memset(&style, 0, sizeof(style));
    style.scale = scale;
    style.bold = bold;
    style.italic = italic;
    style.mono = mono;
    return style;
}

static TintaMermaidPrim prim_zero(void) {
    TintaMermaidPrim prim;
    memset(&prim, 0, sizeof(prim));
    prim.style.scale = 1.0f;
    prim.fill = TINTA_MERMAID_ROLE_NONE;
    prim.stroke = TINTA_MERMAID_ROLE_NONE;
    prim.custom_a = 1.0f;
    return prim;
}

static void prim_destroy(TintaMermaidPrim *prim) {
    if (!prim) return;
    free(prim->pts);
    free(prim->text);
    prim->pts = NULL;
    prim->text = NULL;
    prim->pt_count = 0;
}

static void prims_destroy(TintaMermaidPrim *prims, size_t count) {
    size_t i;
    for (i = 0; i < count; i++) prim_destroy(&prims[i]);
    free(prims);
}

static void builder_destroy_prims(ExtBuilder *b) {
    size_t i;
    if (!b->prims.data) {
        tinta_vec_destroy(&b->prims);
        return;
    }
    for (i = 0; i < b->prims.len; i++) {
        prim_destroy(TINTA_VEC_PTR(TintaMermaidPrim, b->prims, i));
    }
    tinta_vec_destroy(&b->prims);
}

static bool builder_init(ExtBuilder *b, TintaMermaidMeasureFn measure,
                         void *measure_ctx, float scale) {
    memset(b, 0, sizeof(*b));
    b->measure = measure;
    b->measure_ctx = measure_ctx;
    b->scale = scale > 0.0f ? scale : 1.0f;
    return tinta_vec_init(&b->prims, sizeof(TintaMermaidPrim));
}

static void builder_fail(ExtBuilder *b, const char *message) {
    if (b->failed) return;
    b->failed = true;
    free(b->error);
    b->error = dup_cstr(message ? message : "Failed");
}

static TintaMermaidBuilt fail_result(const char *message) {
    TintaMermaidBuilt built;
    memset(&built, 0, sizeof(built));
    built.error = dup_cstr(message ? message : "Failed");
    return built;
}

static TintaMermaidBuilt builder_finish(ExtBuilder *b, float width, float height) {
    TintaMermaidBuilt built;
    memset(&built, 0, sizeof(built));
    if (b->failed) {
        built.error = b->error;
        b->error = NULL;
        builder_destroy_prims(b);
        return built;
    }
    built.ok = true;
    built.width = width;
    built.height = height;
    built.prims = (TintaMermaidPrim *)b->prims.data;
    built.prim_count = b->prims.len;
    memset(&b->prims, 0, sizeof(b->prims));
    return built;
}

static bool prim_set_text(TintaMermaidPrim *prim, const char *text) {
    free(prim->text);
    prim->text = dup_cstr(text ? text : "");
    return prim->text != NULL;
}

static bool prim_set_pts(TintaMermaidPrim *prim, const TintaMermaidExtPoint *pts,
                         size_t count) {
    TintaMermaidExtPoint *copy;
    free(prim->pts);
    prim->pts = NULL;
    prim->pt_count = 0;
    if (!count) return true;
    copy = (TintaMermaidExtPoint *)malloc(count * sizeof(*copy));
    if (!copy) return false;
    memcpy(copy, pts, count * sizeof(*copy));
    prim->pts = copy;
    prim->pt_count = count;
    return true;
}

static TintaMermaidPrim *push_prim(ExtBuilder *b, TintaMermaidPrim *prim) {
    void *slot;
    if (b->failed) {
        prim_destroy(prim);
        return NULL;
    }
    if (b->prims.len >= EXT_MAX_PRIMS) {
        prim_destroy(prim);
        builder_fail(b, "Too many primitives");
        return NULL;
    }
    slot = tinta_vec_push(&b->prims, prim);
    if (!slot) {
        prim_destroy(prim);
        builder_fail(b, "Out of memory");
        return NULL;
    }
    memset(prim, 0, sizeof(*prim));
    return (TintaMermaidPrim *)slot;
}

static TintaMermaidExtSize measure_text(ExtBuilder *b, const char *utf8,
                                       const TintaMermaidTextStyle *style,
                                       float wrap_width) {
    TintaMermaidTextStyle fallback;
    const char *text = utf8 ? utf8 : "";
    size_t len = strlen(text);
    if (!style) {
        fallback = style_make(1.0f, false, false, false);
        style = &fallback;
    }
    if (b->measure) {
        return b->measure(b->measure_ctx, text, len, style, wrap_width);
    }
    {
        TintaMermaidExtSize size;
        size_t i;
        size_t line_len = 0;
        size_t max_line = 0;
        size_t lines = 1;
        for (i = 0; i < len; i++) {
            if (text[i] == '\n') {
                if (line_len > max_line) max_line = line_len;
                line_len = 0;
                lines++;
            } else {
                line_len++;
            }
        }
        if (line_len > max_line) max_line = line_len;
        size.w = (float)max_line * 7.2f * style->scale;
        size.h = (float)lines * 14.0f * style->scale;
        if (wrap_width > 0.0f && size.w > wrap_width) {
            size.h *= size.w / wrap_width;
            size.w = wrap_width;
        }
        return size;
    }
}

static void normalize_left(TintaMermaidBuilt *built) {
    float min_x = 0.0f;
    size_t i;
    float shift;
    if (!built || !built->prims) return;
    for (i = 0; i < built->prim_count; i++) {
        TintaMermaidPrim *prim = &built->prims[i];
        if (prim->type == TINTA_MERMAID_PRIM_SLICE) {
            min_x = minf(min_x, prim->x1 - prim->radius);
        } else if (prim->type == TINTA_MERMAID_PRIM_POLYGON) {
            size_t p;
            for (p = 0; p < prim->pt_count; p++) min_x = minf(min_x, prim->pts[p].x);
        } else {
            min_x = minf(min_x, minf(prim->x1, prim->x2));
        }
    }
    if (min_x >= 0.0f) return;
    shift = -min_x;
    for (i = 0; i < built->prim_count; i++) {
        TintaMermaidPrim *prim = &built->prims[i];
        size_t p;
        prim->x1 += shift;
        prim->x2 += shift;
        for (p = 0; p < prim->pt_count; p++) prim->pts[p].x += shift;
    }
    built->width += shift;
}

static bool emit_cylinder(ExtBuilder *b, const TintaMermaidPrim *paint, float x1,
                          float y1, float x2, float y2, float lid_height) {
    float rx = (x2 - x1) * 0.5f;
    float ry = lid_height * 0.5f;
    float cx = (x1 + x2) * 0.5f;
    float top_cy = y1 + ry;
    float bot_cy = y2 - ry;
    TintaMermaidExtPoint pts[22];
    TintaMermaidPrim body;
    int i;
    const int steps = 10;
    if (bot_cy < top_cy) bot_cy = top_cy;
    for (i = 0; i <= steps; i++) {
        float t = EXT_PI + EXT_PI * (float)i / (float)steps;
        pts[i].x = cx + rx * cosf(t);
        pts[i].y = top_cy + ry * sinf(t);
    }
    for (i = 0; i <= steps; i++) {
        float t = EXT_PI * (float)i / (float)steps;
        pts[steps + 1 + i].x = cx + rx * cosf(t);
        pts[steps + 1 + i].y = bot_cy + ry * sinf(t);
    }
    body = *paint;
    body.type = TINTA_MERMAID_PRIM_POLYGON;
    body.pts = NULL;
    body.pt_count = 0;
    body.text = NULL;
    if (!prim_set_pts(&body, pts, 22)) {
        builder_fail(b, "Out of memory");
        return false;
    }
    if (!push_prim(b, &body)) return false;
    if (paint->stroke != TINTA_MERMAID_ROLE_NONE) {
        for (i = 0; i < steps; i++) {
            float t0 = EXT_PI * (float)i / (float)steps;
            float t1 = EXT_PI * (float)(i + 1) / (float)steps;
            TintaMermaidPrim seam = *paint;
            seam.type = TINTA_MERMAID_PRIM_LINE;
            seam.fill = TINTA_MERMAID_ROLE_NONE;
            seam.pts = NULL;
            seam.pt_count = 0;
            seam.text = NULL;
            seam.x1 = cx + rx * cosf(t0);
            seam.y1 = top_cy + ry * sinf(t0);
            seam.x2 = cx + rx * cosf(t1);
            seam.y2 = top_cy + ry * sinf(t1);
            if (!push_prim(b, &seam)) return false;
        }
    }
    return true;
}

static bool parse_float(View text, float *out) {
    char buffer[64];
    char *end = NULL;
    View trimmed = trim_view(text);
    if (!trimmed.len || trimmed.len >= sizeof(buffer)) return false;
    memcpy(buffer, trimmed.data, trimmed.len);
    buffer[trimmed.len] = 0;
    errno = 0;
    *out = strtof(buffer, &end);
    if (errno || end == buffer) return false;
    while (*end && is_space(*end)) end++;
    return *end == 0;
}

static bool parse_int(View text, int *out) {
    char buffer[32];
    char *end = NULL;
    long value;
    View trimmed = trim_view(text);
    if (!trimmed.len || trimmed.len >= sizeof(buffer)) return false;
    memcpy(buffer, trimmed.data, trimmed.len);
    buffer[trimmed.len] = 0;
    errno = 0;
    value = strtol(buffer, &end, 10);
    if (errno || end == buffer) return false;
    while (*end && is_space(*end)) end++;
    if (*end != 0) return false;
    *out = (int)value;
    return true;
}

static bool parse_double(View text, double *out) {
    char buffer[64];
    char *end = NULL;
    View trimmed = trim_view(text);
    if (!trimmed.len || trimmed.len >= sizeof(buffer)) return false;
    memcpy(buffer, trimmed.data, trimmed.len);
    buffer[trimmed.len] = 0;
    errno = 0;
    *out = strtod(buffer, &end);
    if (errno || end == buffer) return false;
    while (*end && is_space(*end)) end++;
    return *end == 0;
}

static char *unquote_view(View text) {
    text = trim_view(text);
    if (text.len >= 2 && text.data[0] == '"' && text.data[text.len - 1] == '"') {
        text = view_substr(text, 1, text.len - 2);
    }
    return clean_label(text);
}

static bool take_leading_quoted(View *text, char **out) {
    size_t close;
    View value = trim_view(*text);
    if (!value.len || value.data[0] != '"') return false;
    close = find_char(value, '"', 1);
    if (close == SIZE_MAX) return false;
    *out = clean_label(view_substr(value, 1, close - 1));
    *text = trim_view(view_after(value, close + 1));
    return *out != NULL;
}

static char *take_trailing_quoted(View *text) {
    View value = trim_view(*text);
    size_t open;
    char *out;
    if (!value.len || value.data[value.len - 1] != '"') return NULL;
    open = SIZE_MAX;
    if (value.len >= 2) {
        size_t i;
        for (i = value.len - 1; i-- > 0;) {
            if (value.data[i] == '"') {
                open = i;
                break;
            }
        }
    }
    if (open == SIZE_MAX) return NULL;
    out = clean_label(view_substr(value, open + 1, value.len - open - 2));
    *text = trim_view(view_substr(value, 0, open));
    return out;
}

static bool check_item_limit(ExtBuilder *b, size_t count) {
    if (count > EXT_MAX_ITEMS) {
        builder_fail(b, "Too many diagram items");
        return false;
    }
    return true;
}

static char *join_strings(const char *const *parts, size_t count, const char *sep) {
    TintaStr8 out;
    size_t i;
    size_t sep_len = sep ? strlen(sep) : 0;
    if (!tinta_str8_init(&out)) return NULL;
    for (i = 0; i < count; i++) {
        if (i && sep_len && !tinta_str8_append(&out, sep, sep_len)) {
            tinta_str8_destroy(&out);
            return NULL;
        }
        if (parts[i] && !tinta_str8_append(&out, parts[i], strlen(parts[i]))) {
            tinta_str8_destroy(&out);
            return NULL;
        }
    }
    return out.data;
}

static bool parse_bracket_list(View text, TintaVec *items) {
    size_t position = 0;
    text = trim_view(text);
    if (text.len < 2 || text.data[0] != '[' || text.data[text.len - 1] != ']') {
        return false;
    }
    text = view_substr(text, 1, text.len - 2);
    while (position <= text.len) {
        size_t comma = find_char(text, ',', position);
        View part;
        char *item;
        if (comma == SIZE_MAX) comma = text.len;
        part = view_substr(text, position, comma - position);
        item = unquote_view(part);
        if (!item || !tinta_vec_push(items, &item)) {
            free(item);
            return false;
        }
        if (comma == text.len) break;
        position = comma + 1;
    }
    return true;
}

static void free_string_vec(TintaVec *items) {
    size_t i;
    if (!items->data) {
        tinta_vec_destroy(items);
        return;
    }
    for (i = 0; i < items->len; i++) free(TINTA_VEC_AT(char *, *items, i));
    tinta_vec_destroy(items);
}

static View first_keyword(View line) {
    size_t end = 0;
    while (end < line.len && (isalnum((unsigned char)line.data[end]) ||
                              line.data[end] == '-')) {
        end++;
    }
    return view_substr(line, 0, end);
}

static void keyword_lower(View word, char *out, size_t out_size) {
    size_t i;
    size_t n = word.len < out_size - 1 ? word.len : out_size - 1;
    for (i = 0; i < n; i++) out[i] = lower_ascii(word.data[i]);
    out[n] = 0;
}

/* -------------------------------------------------------------------------- */
/* Graph layout used by state / class / ER                                    */
/* -------------------------------------------------------------------------- */

typedef enum ExtDir {
    EXT_DIR_TB,
    EXT_DIR_BT,
    EXT_DIR_LR,
    EXT_DIR_RL
} ExtDir;

typedef struct ExtRect {
    float left, top, right, bottom;
} ExtRect;

typedef struct ExtSize {
    float w, h;
} ExtSize;

typedef struct ExtEdge {
    size_t from;
    size_t to;
    char *label;
} ExtEdge;

typedef struct ExtGraph {
    TintaVec nodes; /* char* labels */
    TintaVec ids;   /* char* ids */
    TintaStringMap id_map;
    TintaVec edges; /* ExtEdge */
    ExtDir direction;
} ExtGraph;

typedef enum ExtMarker {
    EXT_MARK_NONE,
    EXT_MARK_FILLED_ARROW,
    EXT_MARK_OPEN_ARROW,
    EXT_MARK_HOLLOW_TRI,
    EXT_MARK_HOLLOW_DIAMOND,
    EXT_MARK_FILLED_DIAMOND,
    EXT_MARK_CROW_MANY,
    EXT_MARK_ONE,
    EXT_MARK_ZERO_ONE,
    EXT_MARK_ZERO_MANY,
    EXT_MARK_ONE_MANY
} ExtMarker;

typedef struct ExtDecor {
    ExtMarker at_from;
    ExtMarker at_to;
    char *label_from;
    char *label_to;
    bool dashed;
    char *label;
} ExtDecor;

typedef struct ExtRouted {
    TintaMermaidExtPoint pts[8];
    size_t count;
} ExtRouted;

static void graph_init(ExtGraph *g) {
    memset(g, 0, sizeof(*g));
    tinta_vec_init(&g->nodes, sizeof(char *));
    tinta_vec_init(&g->ids, sizeof(char *));
    tinta_vec_init(&g->edges, sizeof(ExtEdge));
    tinta_map_init(&g->id_map);
    g->direction = EXT_DIR_TB;
}

static void graph_destroy(ExtGraph *g) {
    size_t i;
    for (i = 0; i < g->nodes.len; i++) free(TINTA_VEC_AT(char *, g->nodes, i));
    for (i = 0; i < g->ids.len; i++) free(TINTA_VEC_AT(char *, g->ids, i));
    for (i = 0; i < g->edges.len; i++) free(TINTA_VEC_AT(ExtEdge, g->edges, i).label);
    tinta_vec_destroy(&g->nodes);
    tinta_vec_destroy(&g->ids);
    tinta_vec_destroy(&g->edges);
    tinta_map_destroy(&g->id_map);
}

static bool graph_ensure(ExtGraph *g, View id, View label, size_t *index) {
    size_t found;
    char *id_copy;
    char *label_copy;
    if (tinta_map_get(&g->id_map, id.data, id.len, &found)) {
        if (label.len) {
            free(TINTA_VEC_AT(char *, g->nodes, found));
            TINTA_VEC_AT(char *, g->nodes, found) = clean_label(label);
            if (!TINTA_VEC_AT(char *, g->nodes, found)) return false;
        }
        if (index) *index = found;
        return true;
    }
    if (g->nodes.len >= EXT_MAX_ITEMS) return false;
    id_copy = dup_view(id);
    label_copy = clean_label(label.len ? label : id);
    if (!id_copy || !label_copy || !tinta_vec_push(&g->ids, &id_copy) ||
        !tinta_vec_push(&g->nodes, &label_copy) ||
        !tinta_map_set(&g->id_map, id.data, id.len, g->nodes.len - 1)) {
        free(id_copy);
        free(label_copy);
        return false;
    }
    if (index) *index = g->nodes.len - 1;
    return true;
}

static bool graph_add_edge(ExtGraph *g, size_t from, size_t to, const char *label) {
    ExtEdge edge;
    memset(&edge, 0, sizeof(edge));
    edge.from = from;
    edge.to = to;
    edge.label = dup_cstr(label ? label : "");
    if (!edge.label || !tinta_vec_push(&g->edges, &edge)) {
        free(edge.label);
        return false;
    }
    return true;
}

static void acyclic_edges(const ExtGraph *g, ExtEdge *ranking, bool *reversed) {
    size_t count = g->nodes.len;
    size_t edge_count = g->edges.len;
    unsigned char *color;
    size_t *outdeg;
    size_t *out_off;
    size_t *out_edges;
    size_t *stack;
    size_t *next;
    size_t *indegree;
    size_t i;
    size_t cursor = 0;
    memcpy(ranking, g->edges.data, edge_count * sizeof(ExtEdge));
    memset(reversed, 0, edge_count * sizeof(bool));
    color = (unsigned char *)calloc(count, 1);
    outdeg = (size_t *)calloc(count, sizeof(size_t));
    out_off = (size_t *)calloc(count + 1, sizeof(size_t));
    out_edges = (size_t *)calloc(edge_count ? edge_count : 1, sizeof(size_t));
    stack = (size_t *)malloc((count + 1) * sizeof(size_t));
    next = (size_t *)calloc(count, sizeof(size_t));
    indegree = (size_t *)calloc(count, sizeof(size_t));
    if (!color || !outdeg || !out_off || !out_edges || !stack || !next || !indegree) {
        free(color); free(outdeg); free(out_off); free(out_edges);
        free(stack); free(next); free(indegree);
        return;
    }
    for (i = 0; i < edge_count; i++) {
        ExtEdge *e = &TINTA_VEC_AT(ExtEdge, g->edges, i);
        if (e->from < count && e->to < count && e->from != e->to) {
            outdeg[e->from]++;
            indegree[e->to]++;
        }
    }
    for (i = 1; i <= count; i++) out_off[i] = out_off[i - 1] + outdeg[i - 1];
    memcpy(outdeg, out_off, count * sizeof(size_t));
    for (i = 0; i < edge_count; i++) {
        ExtEdge *e = &TINTA_VEC_AT(ExtEdge, g->edges, i);
        if (e->from < count && e->to < count && e->from != e->to) {
            out_edges[outdeg[e->from]++] = i;
        }
    }
    for (i = 0; i < count; i++) {
        if (color[i] != 0) continue;
        if (indegree[i] != 0) continue;
        stack[0] = i;
        cursor = 1;
        color[i] = 1;
        while (cursor) {
            size_t node = stack[cursor - 1];
            size_t begin = out_off[node];
            size_t end = out_off[node + 1];
            if (next[node] < end - begin) {
                size_t edge_index = out_edges[begin + next[node]++];
                size_t target = TINTA_VEC_AT(ExtEdge, g->edges, edge_index).to;
                if (color[target] == 1) {
                    reversed[edge_index] = true;
                } else if (color[target] == 0) {
                    color[target] = 1;
                    stack[cursor++] = target;
                }
            } else {
                color[node] = 2;
                cursor--;
            }
        }
    }
    for (i = 0; i < count; i++) {
        if (color[i] != 0) continue;
        stack[0] = i;
        cursor = 1;
        color[i] = 1;
        while (cursor) {
            size_t node = stack[cursor - 1];
            size_t begin = out_off[node];
            size_t end = out_off[node + 1];
            if (next[node] < end - begin) {
                size_t edge_index = out_edges[begin + next[node]++];
                size_t target = TINTA_VEC_AT(ExtEdge, g->edges, edge_index).to;
                if (color[target] == 1) {
                    reversed[edge_index] = true;
                } else if (color[target] == 0) {
                    color[target] = 1;
                    stack[cursor++] = target;
                }
            } else {
                color[node] = 2;
                cursor--;
            }
        }
    }
    for (i = 0; i < edge_count; i++) {
        if (reversed[i]) {
            size_t tmp = ranking[i].from;
            ranking[i].from = ranking[i].to;
            ranking[i].to = tmp;
        }
    }
    free(color); free(outdeg); free(out_off); free(out_edges);
    free(stack); free(next); free(indegree);
}

static bool layout_graph(const ExtGraph *g, const ExtEdge *ranking_edges,
                         const ExtSize *sizes, float node_gap, float rank_gap,
                         ExtRect *rects, size_t *ranks_out, float *width,
                         float *height) {
    size_t count = g->nodes.len;
    size_t edge_count = g->edges.len;
    size_t i;
    size_t *indegree;
    size_t *rank;
    unsigned char *processed;
    size_t *queue;
    size_t qh = 0, qt = 0;
    size_t max_rank = 0;
    bool processed_any = false;
    size_t next_rank;
    size_t *order_count;
    size_t **rank_nodes;
    float *order;
    bool vertical;
    if (!count) return false;
    indegree = (size_t *)calloc(count, sizeof(size_t));
    rank = (size_t *)calloc(count, sizeof(size_t));
    processed = (unsigned char *)calloc(count, 1);
    queue = (size_t *)malloc(count * sizeof(size_t));
    order = (float *)calloc(count, sizeof(float));
    if (!indegree || !rank || !processed || !queue || !order) {
        free(indegree); free(rank); free(processed); free(queue); free(order);
        return false;
    }
    for (i = 0; i < edge_count; i++) {
        if (ranking_edges[i].from < count && ranking_edges[i].to < count &&
            ranking_edges[i].from != ranking_edges[i].to) {
            indegree[ranking_edges[i].to]++;
        }
    }
    for (i = 0; i < count; i++) {
        if (indegree[i] == 0) queue[qt++] = i;
    }
    while (qh < qt) {
        size_t node = queue[qh++];
        processed[node] = 1;
        processed_any = true;
        if (rank[node] > max_rank) max_rank = rank[node];
        for (i = 0; i < edge_count; i++) {
            if (ranking_edges[i].from == node && ranking_edges[i].to < count &&
                ranking_edges[i].from != ranking_edges[i].to) {
                size_t target = ranking_edges[i].to;
                if (rank[node] + 1 > rank[target]) rank[target] = rank[node] + 1;
                if (--indegree[target] == 0) queue[qt++] = target;
            }
        }
    }
    next_rank = processed_any ? max_rank + 1 : 0;
    for (i = 0; i < count; i++) {
        if (!processed[i]) rank[i] = next_rank++;
        if (rank[i] > max_rank) max_rank = rank[i];
    }
    order_count = (size_t *)calloc(max_rank + 1, sizeof(size_t));
    rank_nodes = (size_t **)calloc(max_rank + 1, sizeof(size_t *));
    if (!order_count || !rank_nodes) {
        free(indegree); free(rank); free(processed); free(queue); free(order);
        free(order_count); free(rank_nodes);
        return false;
    }
    for (i = 0; i < count; i++) order_count[rank[i]]++;
    for (i = 0; i <= max_rank; i++) {
        rank_nodes[i] = (size_t *)malloc(order_count[i] * sizeof(size_t));
        order_count[i] = 0;
    }
    for (i = 0; i < count; i++) {
        rank_nodes[rank[i]][order_count[rank[i]]++] = i;
    }
    for (i = 1; i <= max_rank; i++) {
        size_t a, left;
        for (left = 1; left < order_count[i]; left++) {
            size_t node = rank_nodes[i][left];
            float bary = (float)node;
            float total = 0.0f;
            size_t n = 0;
            size_t e;
            for (e = 0; e < edge_count; e++) {
                if (ranking_edges[e].to == node && ranking_edges[e].from < count &&
                    rank[ranking_edges[e].from] < i) {
                    total += order[ranking_edges[e].from];
                    n++;
                }
            }
            if (n) bary = total / (float)n;
            for (a = left; a > 0; a--) {
                size_t other = rank_nodes[i][a - 1];
                float other_bary = (float)other;
                float ot = 0.0f;
                size_t on = 0;
                for (e = 0; e < edge_count; e++) {
                    if (ranking_edges[e].to == other && ranking_edges[e].from < count &&
                        rank[ranking_edges[e].from] < i) {
                        ot += order[ranking_edges[e].from];
                        on++;
                    }
                }
                if (on) other_bary = ot / (float)on;
                if (other_bary <= bary) break;
                rank_nodes[i][a] = other;
            }
            rank_nodes[i][a] = node;
        }
        for (a = 0; a < order_count[i]; a++) order[rank_nodes[i][a]] = (float)a;
    }
    for (i = 0; i < order_count[0]; i++) order[rank_nodes[0][i]] = (float)i;
    vertical = g->direction == EXT_DIR_TB || g->direction == EXT_DIR_BT;
    *width = 0.0f;
    *height = 0.0f;
    if (vertical) {
        float *rank_w = (float *)calloc(max_rank + 1, sizeof(float));
        float *rank_h = (float *)calloc(max_rank + 1, sizeof(float));
        float y = 0.0f;
        size_t level;
        for (level = 0; level <= max_rank; level++) {
            size_t n;
            for (n = 0; n < order_count[level]; n++) {
                size_t node = rank_nodes[level][n];
                rank_w[level] += maxf(1.0f, sizes[node].w);
                rank_h[level] = maxf(rank_h[level], maxf(1.0f, sizes[node].h));
            }
            if (order_count[level] > 1) {
                rank_w[level] += node_gap * (float)(order_count[level] - 1);
            }
            *width = maxf(*width, rank_w[level]);
        }
        for (level = 0; level <= max_rank; level++) {
            float x = (*width - rank_w[level]) * 0.5f;
            size_t n;
            for (n = 0; n < order_count[level]; n++) {
                size_t node = rank_nodes[level][n];
                float w = maxf(1.0f, sizes[node].w);
                float h = maxf(1.0f, sizes[node].h);
                float node_y = y + (rank_h[level] - h) * 0.5f;
                rects[node].left = x;
                rects[node].top = node_y;
                rects[node].right = x + w;
                rects[node].bottom = node_y + h;
                x += w + node_gap;
            }
            y += rank_h[level];
            if (level < max_rank) y += rank_gap;
        }
        *height = y;
        if (g->direction == EXT_DIR_BT) {
            for (i = 0; i < count; i++) {
                float old_top = rects[i].top;
                rects[i].top = *height - rects[i].bottom;
                rects[i].bottom = *height - old_top;
            }
        }
        free(rank_w);
        free(rank_h);
    } else {
        float *rank_w = (float *)calloc(max_rank + 1, sizeof(float));
        float *rank_h = (float *)calloc(max_rank + 1, sizeof(float));
        float x = 0.0f;
        size_t level;
        for (level = 0; level <= max_rank; level++) {
            size_t n;
            for (n = 0; n < order_count[level]; n++) {
                size_t node = rank_nodes[level][n];
                rank_w[level] = maxf(rank_w[level], maxf(1.0f, sizes[node].w));
                rank_h[level] += maxf(1.0f, sizes[node].h);
            }
            if (order_count[level] > 1) {
                rank_h[level] += node_gap * (float)(order_count[level] - 1);
            }
            *height = maxf(*height, rank_h[level]);
        }
        for (level = 0; level <= max_rank; level++) {
            float y = (*height - rank_h[level]) * 0.5f;
            size_t n;
            for (n = 0; n < order_count[level]; n++) {
                size_t node = rank_nodes[level][n];
                float w = maxf(1.0f, sizes[node].w);
                float h = maxf(1.0f, sizes[node].h);
                float node_x = x + (rank_w[level] - w) * 0.5f;
                rects[node].left = node_x;
                rects[node].top = y;
                rects[node].right = node_x + w;
                rects[node].bottom = y + h;
                y += h + node_gap;
            }
            x += rank_w[level];
            if (level < max_rank) x += rank_gap;
        }
        *width = x;
        if (g->direction == EXT_DIR_RL) {
            for (i = 0; i < count; i++) {
                float old_left = rects[i].left;
                rects[i].left = *width - rects[i].right;
                rects[i].right = *width - old_left;
            }
        }
        free(rank_w);
        free(rank_h);
    }
    for (i = 0; i < count; i++) ranks_out[i] = rank[i];
    for (i = 0; i <= max_rank; i++) free(rank_nodes[i]);
    free(rank_nodes);
    free(order_count);
    free(indegree); free(rank); free(processed); free(queue); free(order);
    return true;
}

static void route_edges(const ExtGraph *g, const ExtRect *rects,
                        const size_t *ranks, float scale, ExtRouted *routed,
                        float *max_right, float *max_bottom) {
    size_t i;
    bool vertical = g->direction == EXT_DIR_TB || g->direction == EXT_DIR_BT;
    bool top_to_bottom = g->direction == EXT_DIR_TB;
    bool left_to_right = g->direction == EXT_DIR_LR;
    size_t exterior_lane = 0;
    for (i = 0; i < g->edges.len; i++) {
        ExtEdge *edge = &TINTA_VEC_AT(ExtEdge, g->edges, i);
        const ExtRect *from;
        const ExtRect *to;
        float from_cx, from_cy, to_cx, to_cy;
        bool self_loop;
        bool skips = false;
        ExtRouted *r = &routed[i];
        size_t p;
        r->count = 0;
        if (edge->from >= g->nodes.len || edge->to >= g->nodes.len) continue;
        from = &rects[edge->from];
        to = &rects[edge->to];
        from_cx = (from->left + from->right) * 0.5f;
        from_cy = (from->top + from->bottom) * 0.5f;
        to_cx = (to->left + to->right) * 0.5f;
        to_cy = (to->top + to->bottom) * 0.5f;
        self_loop = edge->from == edge->to;
        if (ranks[edge->from] > ranks[edge->to]) {
            skips = ranks[edge->from] - ranks[edge->to] > 1;
        } else {
            skips = ranks[edge->to] - ranks[edge->from] > 1;
        }
        if (self_loop) {
            float lane = (30.0f + (float)exterior_lane++ * 14.0f) * scale;
            r->pts[0].x = from->right; r->pts[0].y = from_cy - 8.0f * scale;
            r->pts[1].x = from->right + lane; r->pts[1].y = from_cy - 8.0f * scale;
            r->pts[2].x = from->right + lane; r->pts[2].y = from_cy + 8.0f * scale;
            r->pts[3].x = from->right; r->pts[3].y = from_cy + 8.0f * scale;
            r->count = 4;
        } else if (vertical) {
            bool forward = !skips && (top_to_bottom ? to_cy > from_cy : to_cy < from_cy);
            if (forward) {
                float start_y = top_to_bottom ? from->bottom : from->top;
                float end_y = top_to_bottom ? to->top : to->bottom;
                float middle = (start_y + end_y) * 0.5f;
                r->pts[0].x = from_cx; r->pts[0].y = start_y;
                r->pts[1].x = from_cx; r->pts[1].y = middle;
                r->pts[2].x = to_cx; r->pts[2].y = middle;
                r->pts[3].x = to_cx; r->pts[3].y = end_y;
                r->count = 4;
            } else {
                float lane = (30.0f + (float)exterior_lane++ * 14.0f) * scale;
                float lane_x = maxf(from->right, to->right) + lane;
                r->pts[0].x = from->right; r->pts[0].y = from_cy;
                r->pts[1].x = lane_x; r->pts[1].y = from_cy;
                r->pts[2].x = lane_x; r->pts[2].y = to_cy;
                r->pts[3].x = to->right; r->pts[3].y = to_cy;
                r->count = 4;
            }
        } else {
            bool forward = !skips && (left_to_right ? to_cx > from_cx : to_cx < from_cx);
            if (forward) {
                float start_x = left_to_right ? from->right : from->left;
                float end_x = left_to_right ? to->left : to->right;
                float middle = (start_x + end_x) * 0.5f;
                r->pts[0].x = start_x; r->pts[0].y = from_cy;
                r->pts[1].x = middle; r->pts[1].y = from_cy;
                r->pts[2].x = middle; r->pts[2].y = to_cy;
                r->pts[3].x = end_x; r->pts[3].y = to_cy;
                r->count = 4;
            } else {
                float lane = (30.0f + (float)exterior_lane++ * 14.0f) * scale;
                float lane_y = maxf(from->bottom, to->bottom) + lane;
                r->pts[0].x = from_cx; r->pts[0].y = from->bottom;
                r->pts[1].x = from_cx; r->pts[1].y = lane_y;
                r->pts[2].x = to_cx; r->pts[2].y = lane_y;
                r->pts[3].x = to_cx; r->pts[3].y = to->bottom;
                r->count = 4;
            }
        }
        for (p = 0; p < r->count; p++) {
            *max_right = maxf(*max_right, r->pts[p].x);
            *max_bottom = maxf(*max_bottom, r->pts[p].y);
        }
    }
}

static void dedupe_points(ExtRouted *r) {
    size_t i;
    for (i = r->count; i-- > 1;) {
        if (fabsf(r->pts[i].x - r->pts[i - 1].x) < 0.01f &&
            fabsf(r->pts[i].y - r->pts[i - 1].y) < 0.01f) {
            size_t j;
            for (j = i; j + 1 < r->count; j++) r->pts[j] = r->pts[j + 1];
            r->count--;
        }
    }
}

static bool emit_line_pts(ExtBuilder *b, TintaMermaidExtPoint a,
                          TintaMermaidExtPoint c, float scale) {
    TintaMermaidPrim prim = prim_zero();
    prim.type = TINTA_MERMAID_PRIM_LINE;
    prim.x1 = a.x; prim.y1 = a.y; prim.x2 = c.x; prim.y2 = c.y;
    prim.stroke = TINTA_MERMAID_ROLE_MUTED;
    prim.stroke_width = 1.4f * scale;
    return push_prim(b, &prim) != NULL;
}

static bool emit_poly(ExtBuilder *b, const TintaMermaidExtPoint *pts, size_t n,
                      TintaMermaidRole fill, TintaMermaidRole stroke, float scale) {
    TintaMermaidPrim prim = prim_zero();
    prim.type = TINTA_MERMAID_PRIM_POLYGON;
    prim.fill = fill;
    prim.stroke = stroke;
    prim.stroke_width = 1.3f * scale;
    if (!prim_set_pts(&prim, pts, n)) {
        builder_fail(b, "Out of memory");
        return false;
    }
    return push_prim(b, &prim) != NULL;
}

static bool emit_marker(ExtBuilder *b, ExtRouted *r, bool at_start, ExtMarker marker,
                        float scale) {
    TintaMermaidExtPoint *tip;
    const TintaMermaidExtPoint *neighbor;
    float dx, dy, length, px, py, depth;
    if (marker == EXT_MARK_NONE || r->count < 2) return true;
    tip = at_start ? &r->pts[0] : &r->pts[r->count - 1];
    neighbor = at_start ? &r->pts[1] : &r->pts[r->count - 2];
    dx = neighbor->x - tip->x;
    dy = neighbor->y - tip->y;
    length = sqrtf(dx * dx + dy * dy);
    if (length < 0.01f) return true;
    dx /= length;
    dy /= length;
    px = -dy;
    py = dx;
    depth = 11.0f * scale;
    switch (marker) {
        case EXT_MARK_FILLED_ARROW: {
            float wing = 4.5f * scale;
            TintaMermaidExtPoint pts[3];
            pts[0] = *tip;
            pts[1].x = tip->x + dx * depth * 0.85f + px * wing;
            pts[1].y = tip->y + dy * depth * 0.85f + py * wing;
            pts[2].x = tip->x + dx * depth * 0.85f - px * wing;
            pts[2].y = tip->y + dy * depth * 0.85f - py * wing;
            if (!emit_poly(b, pts, 3, TINTA_MERMAID_ROLE_MUTED,
                           TINTA_MERMAID_ROLE_NONE, scale)) return false;
            tip->x += dx * depth * 0.6f;
            tip->y += dy * depth * 0.6f;
            break;
        }
        case EXT_MARK_OPEN_ARROW: {
            float wing = 4.5f * scale;
            TintaMermaidExtPoint a, c;
            a.x = tip->x + dx * depth * 0.85f + px * wing;
            a.y = tip->y + dy * depth * 0.85f + py * wing;
            c.x = tip->x + dx * depth * 0.85f - px * wing;
            c.y = tip->y + dy * depth * 0.85f - py * wing;
            if (!emit_line_pts(b, *tip, a, scale) ||
                !emit_line_pts(b, *tip, c, scale)) return false;
            break;
        }
        case EXT_MARK_HOLLOW_TRI: {
            float wing = 6.0f * scale;
            float tri = depth * 1.15f;
            TintaMermaidExtPoint pts[3];
            pts[0] = *tip;
            pts[1].x = tip->x + dx * tri + px * wing;
            pts[1].y = tip->y + dy * tri + py * wing;
            pts[2].x = tip->x + dx * tri - px * wing;
            pts[2].y = tip->y + dy * tri - py * wing;
            if (!emit_poly(b, pts, 3, TINTA_MERMAID_ROLE_BACKGROUND,
                           TINTA_MERMAID_ROLE_MUTED, scale)) return false;
            tip->x += dx * tri;
            tip->y += dy * tri;
            break;
        }
        case EXT_MARK_HOLLOW_DIAMOND:
        case EXT_MARK_FILLED_DIAMOND: {
            float wing = 5.0f * scale;
            float half = depth * 0.75f;
            TintaMermaidExtPoint pts[4];
            pts[0] = *tip;
            pts[1].x = tip->x + dx * half + px * wing;
            pts[1].y = tip->y + dy * half + py * wing;
            pts[2].x = tip->x + dx * half * 2.0f;
            pts[2].y = tip->y + dy * half * 2.0f;
            pts[3].x = tip->x + dx * half - px * wing;
            pts[3].y = tip->y + dy * half - py * wing;
            if (!emit_poly(b, pts, 4,
                           marker == EXT_MARK_FILLED_DIAMOND
                               ? TINTA_MERMAID_ROLE_MUTED
                               : TINTA_MERMAID_ROLE_BACKGROUND,
                           TINTA_MERMAID_ROLE_MUTED, scale)) return false;
            tip->x += dx * half * 2.0f;
            tip->y += dy * half * 2.0f;
            break;
        }
        case EXT_MARK_CROW_MANY:
        case EXT_MARK_ZERO_MANY:
        case EXT_MARK_ONE_MANY: {
            float wing = 5.5f * scale;
            TintaMermaidExtPoint base;
            base.x = tip->x + dx * depth;
            base.y = tip->y + dy * depth;
            {
                TintaMermaidExtPoint w1, w2;
                w1.x = tip->x + px * wing; w1.y = tip->y + py * wing;
                w2.x = tip->x - px * wing; w2.y = tip->y - py * wing;
                if (!emit_line_pts(b, base, *tip, scale) ||
                    !emit_line_pts(b, base, w1, scale) ||
                    !emit_line_pts(b, base, w2, scale)) return false;
            }
            if (marker == EXT_MARK_ZERO_MANY) {
                float rad = 3.5f * scale;
                TintaMermaidPrim circle = prim_zero();
                circle.type = TINTA_MERMAID_PRIM_ELLIPSE;
                circle.x1 = base.x + dx * (rad + 2.0f * scale) - rad;
                circle.y1 = base.y + dy * (rad + 2.0f * scale) - rad;
                circle.x2 = circle.x1 + rad * 2.0f;
                circle.y2 = circle.y1 + rad * 2.0f;
                circle.fill = TINTA_MERMAID_ROLE_BACKGROUND;
                circle.stroke = TINTA_MERMAID_ROLE_MUTED;
                circle.stroke_width = 1.3f * scale;
                if (!push_prim(b, &circle)) return false;
            } else if (marker == EXT_MARK_ONE_MANY) {
                float bar_at = depth + 4.0f * scale;
                float wing2 = 5.0f * scale;
                TintaMermaidExtPoint a, c;
                a.x = tip->x + dx * bar_at + px * wing2;
                a.y = tip->y + dy * bar_at + py * wing2;
                c.x = tip->x + dx * bar_at - px * wing2;
                c.y = tip->y + dy * bar_at - py * wing2;
                if (!emit_line_pts(b, a, c, scale)) return false;
            }
            break;
        }
        case EXT_MARK_ONE: {
            float wing = 5.0f * scale;
            float ats[2] = {7.0f, 11.0f};
            int k;
            for (k = 0; k < 2; k++) {
                float d2 = ats[k] * scale;
                TintaMermaidExtPoint a, c;
                a.x = tip->x + dx * d2 + px * wing;
                a.y = tip->y + dy * d2 + py * wing;
                c.x = tip->x + dx * d2 - px * wing;
                c.y = tip->y + dy * d2 - py * wing;
                if (!emit_line_pts(b, a, c, scale)) return false;
            }
            break;
        }
        case EXT_MARK_ZERO_ONE: {
            float wing = 5.0f * scale;
            float bar_at = 7.0f * scale;
            float rad = 3.5f * scale;
            float circle_at = bar_at + 3.0f * scale + rad;
            TintaMermaidExtPoint a, c;
            TintaMermaidPrim circle = prim_zero();
            a.x = tip->x + dx * bar_at + px * wing;
            a.y = tip->y + dy * bar_at + py * wing;
            c.x = tip->x + dx * bar_at - px * wing;
            c.y = tip->y + dy * bar_at - py * wing;
            if (!emit_line_pts(b, a, c, scale)) return false;
            circle.type = TINTA_MERMAID_PRIM_ELLIPSE;
            circle.x1 = tip->x + dx * circle_at - rad;
            circle.y1 = tip->y + dy * circle_at - rad;
            circle.x2 = circle.x1 + rad * 2.0f;
            circle.y2 = circle.y1 + rad * 2.0f;
            circle.fill = TINTA_MERMAID_ROLE_BACKGROUND;
            circle.stroke = TINTA_MERMAID_ROLE_MUTED;
            circle.stroke_width = 1.3f * scale;
            if (!push_prim(b, &circle)) return false;
            break;
        }
        default:
            break;
    }
    return !b->failed;
}

static bool emit_edges(ExtBuilder *b, const ExtGraph *g, ExtRouted *routed,
                       const ExtDecor *decors) {
    TintaMermaidTextStyle label_style = style_make(0.9f, false, false, false);
    size_t i;
    float scale = b->scale;
    for (i = 0; i < g->edges.len; i++) {
        ExtRouted *r = &routed[i];
        const ExtDecor *decor = &decors[i];
        const char *label;
        size_t p;
        if (r->count < 2) continue;
        dedupe_points(r);
        if (r->count < 2) continue;
        if (!emit_marker(b, r, true, decor->at_from, scale) ||
            !emit_marker(b, r, false, decor->at_to, scale)) return false;
        for (p = 1; p < r->count; p++) {
            TintaMermaidPrim line = prim_zero();
            line.type = TINTA_MERMAID_PRIM_LINE;
            line.x1 = r->pts[p - 1].x;
            line.y1 = r->pts[p - 1].y;
            line.x2 = r->pts[p].x;
            line.y2 = r->pts[p].y;
            line.stroke = TINTA_MERMAID_ROLE_MUTED;
            line.stroke_width = 1.4f * scale;
            line.dashed = decor->dashed;
            if (!push_prim(b, &line)) return false;
        }
        label = decor->label && decor->label[0] ? decor->label
                                                : TINTA_VEC_AT(ExtEdge, g->edges, i).label;
        if (label && label[0]) {
            TintaMermaidExtSize size = measure_text(b, label, &label_style, 0.0f);
            float total = 0.0f;
            float remaining;
            float cx, cy;
            TintaMermaidPrim chip = prim_zero();
            TintaMermaidPrim text = prim_zero();
            for (p = 1; p < r->count; p++) {
                total += fabsf(r->pts[p].x - r->pts[p - 1].x) +
                         fabsf(r->pts[p].y - r->pts[p - 1].y);
            }
            remaining = total * 0.5f;
            cx = (r->pts[0].x + r->pts[r->count - 1].x) * 0.5f;
            cy = (r->pts[0].y + r->pts[r->count - 1].y) * 0.5f;
            for (p = 1; p < r->count; p++) {
                float segment = fabsf(r->pts[p].x - r->pts[p - 1].x) +
                                fabsf(r->pts[p].y - r->pts[p - 1].y);
                if (segment >= remaining && segment > 0.0f) {
                    float t = remaining / segment;
                    cx = r->pts[p - 1].x + (r->pts[p].x - r->pts[p - 1].x) * t;
                    cy = r->pts[p - 1].y + (r->pts[p].y - r->pts[p - 1].y) * t;
                    break;
                }
                remaining -= segment;
            }
            chip.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            chip.radius = 4.0f * scale;
            chip.x1 = cx - size.w * 0.5f - 5.0f * scale;
            chip.y1 = cy - size.h * 0.5f - 2.0f * scale;
            chip.x2 = cx + size.w * 0.5f + 5.0f * scale;
            chip.y2 = cy + size.h * 0.5f + 2.0f * scale;
            chip.fill = TINTA_MERMAID_ROLE_FILL;
            chip.stroke = TINTA_MERMAID_ROLE_MUTED;
            chip.stroke_width = 1.0f * scale;
            if (!push_prim(b, &chip)) return false;
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = label_style;
            text.fill = TINTA_MERMAID_ROLE_TEXT;
            text.x1 = chip.x1; text.y1 = chip.y1; text.x2 = chip.x2; text.y2 = chip.y2;
            if (!prim_set_text(&text, label) || !push_prim(b, &text)) return false;
        }
        {
            int end;
            for (end = 0; end < 2; end++) {
                const char *value = end ? decor->label_to : decor->label_from;
                TintaMermaidExtSize size;
                const TintaMermaidExtPoint *tip;
                const TintaMermaidExtPoint *neighbor;
                float dx, dy, length, along_x, along_y, side_x, side_y;
                TintaMermaidPrim text;
                if (!value || !value[0] || r->count < 2) continue;
                size = measure_text(b, value, &label_style, 0.0f);
                tip = end ? &r->pts[r->count - 1] : &r->pts[0];
                neighbor = end ? &r->pts[r->count - 2] : &r->pts[1];
                dx = neighbor->x - tip->x;
                dy = neighbor->y - tip->y;
                length = sqrtf(dx * dx + dy * dy);
                if (length < 0.01f) continue;
                dx /= length;
                dy /= length;
                along_x = tip->x + dx * 16.0f * scale;
                along_y = tip->y + dy * 16.0f * scale;
                side_x = -dy;
                side_y = dx;
                text = prim_zero();
                text.type = TINTA_MERMAID_PRIM_TEXT;
                text.style = label_style;
                text.fill = TINTA_MERMAID_ROLE_MUTED;
                text.align_h = -1;
                text.x1 = along_x + side_x * 8.0f * scale -
                          (side_x < -0.5f ? size.w : side_x > 0.5f ? 0.0f : size.w * 0.5f);
                text.y1 = along_y + side_y * 8.0f * scale -
                          (side_y < -0.5f ? size.h : side_y > 0.5f ? 0.0f : size.h * 0.5f);
                text.x2 = text.x1 + size.w;
                text.y2 = text.y1 + size.h;
                if (!prim_set_text(&text, value) || !push_prim(b, &text)) return false;
            }
        }
    }
    return !b->failed;
}

static TintaMermaidExtPoint clip_to_rect(float cx, float cy, float ox, float oy,
                                         float x1, float y1, float x2, float y2) {
    TintaMermaidExtPoint p;
    float dx = ox - cx;
    float dy = oy - cy;
    float t = 1.0f;
    if (dx > 0.0001f) t = minf(t, (x2 - cx) / dx);
    if (dx < -0.0001f) t = minf(t, (x1 - cx) / dx);
    if (dy > 0.0001f) t = minf(t, (y2 - cy) / dy);
    if (dy < -0.0001f) t = minf(t, (y1 - cy) / dy);
    p.x = cx + dx * t;
    p.y = cy + dy * t;
    return p;
}

static bool split_args(View rest, TintaVec *args) {
    size_t depth = 0;
    bool in_quote = false;
    TintaStr8 current;
    size_t i;
    rest = trim_view(rest);
    if (!tinta_vec_init(args, sizeof(char *))) return false;
    if (!rest.len || rest.data[0] != '(') {
        tinta_vec_destroy(args);
        return false;
    }
    if (!tinta_str8_init(&current)) {
        tinta_vec_destroy(args);
        return false;
    }
    for (i = 0; i < rest.len; i++) {
        char c = rest.data[i];
        if (in_quote) {
            if (c == '"') in_quote = false;
            else if (!tinta_str8_append_char(&current, c)) goto fail;
            continue;
        }
        if (c == '"') {
            in_quote = true;
            continue;
        }
        if (c == '(') {
            depth++;
            if (depth == 1) continue;
        }
        if (c == ')') {
            depth--;
            if (depth == 0) {
                char *arg = dup_view(trim_view(view_make(current.data, current.len)));
                if (!arg || !tinta_vec_push(args, &arg)) {
                    free(arg);
                    goto fail;
                }
                tinta_str8_destroy(&current);
                return true;
            }
        }
        if (c == ',' && depth == 1) {
            char *arg = dup_view(trim_view(view_make(current.data, current.len)));
            if (!arg || !tinta_vec_push(args, &arg)) {
                free(arg);
                goto fail;
            }
            tinta_str8_clear(&current);
            continue;
        }
        if (!tinta_str8_append_char(&current, c)) goto fail;
    }
fail:
    tinta_str8_destroy(&current);
    free_string_vec(args);
    return false;
}

typedef struct IndentedLine {
    int indent;
    View text;
} IndentedLine;

static bool collect_indented_lines(const char *source, size_t length,
                                   TintaVec *lines) {
    size_t position = 0;
    if (!tinta_vec_init(lines, sizeof(IndentedLine))) return false;
    if (!source) {
        length = 0;
        source = "";
    }
    while (position <= length) {
        size_t newline = position;
        View raw;
        int indent = 0;
        size_t start = 0;
        View line;
        IndentedLine entry;
        while (newline < length && source[newline] != '\n') newline++;
        raw = view_make(source + position, newline - position);
        while (start < raw.len && (raw.data[start] == ' ' || raw.data[start] == '\t')) {
            indent += raw.data[start] == '\t' ? 4 : 1;
            start++;
        }
        line = trim_view(view_after(raw, start));
        if (line.len && !(line.len >= 2 && line.data[0] == '%' && line.data[1] == '%')) {
            entry.indent = indent;
            entry.text = line;
            if (!tinta_vec_push(lines, &entry)) {
                tinta_vec_destroy(lines);
                return false;
            }
        }
        if (newline == length) break;
        position = newline + 1;
    }
    return true;
}

static char *read_label(View value) {
    value = trim_view(value);
    if (value.len >= 2 && value.data[0] == '"') {
        size_t close = find_char(value, '"', 1);
        if (close != SIZE_MAX) return clean_label(view_substr(value, 1, close - 1));
    }
    return clean_label(value);
}

static void set_dir(ExtGraph *g, View rest) {
    if (view_eq_text(rest, "LR")) g->direction = EXT_DIR_LR;
    else if (view_eq_text(rest, "RL")) g->direction = EXT_DIR_RL;
    else if (view_eq_text(rest, "BT")) g->direction = EXT_DIR_BT;
    else g->direction = EXT_DIR_TB;
}

static char *format_float_value(float value) {
    char buffer[48];
    float rounded = floorf(value * 100.0f + 0.5f) / 100.0f;
    if (rounded == floorf(rounded)) {
        snprintf(buffer, sizeof(buffer), "%d", (int)rounded);
    } else {
        snprintf(buffer, sizeof(buffer), "%.2f", rounded);
    }
    return dup_cstr(buffer);
}

/* -------------------------------------------------------------------------- */
/* Pie                                                                        */
/* -------------------------------------------------------------------------- */

static TintaMermaidBuilt build_pie(const char *source, size_t length,
                                   TintaMermaidMeasureFn measure, void *ctx,
                                   float scale) {
    ExtBuilder b;
    TintaVec lines;
    TintaVec labels;
    TintaVec values;
    bool show_data = false;
    char *title = NULL;
    bool saw_header = false;
    size_t i;
    float total = 0.0f;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle legend_style = style_make(1.0f, false, false, false);
    TintaMermaidTextStyle slice_style = style_make(0.9f, true, false, false);
    float radius;
    float y;
    float legend_width = 0.0f;
    float diagram_width;
    float center_x, center_y;
    float angle;
    float legend_row_h = 0.0f;
    float legend_h;
    float legend_x, legend_y;
    TintaVec legend_labels;
    TintaVec legend_sizes;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&labels, sizeof(char *));
    tinta_vec_init(&values, sizeof(float));
    tinta_vec_init(&legend_labels, sizeof(char *));
    tinta_vec_init(&legend_sizes, sizeof(TintaMermaidExtSize));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "pie", &rest)) {
                builder_fail(&b, "Expected pie header");
                goto done;
            }
            saw_header = true;
            if (starts_with_word(rest, "showData", &rest)) show_data = true;
            {
                View title_rest;
                if (starts_with_word(rest, "title", &title_rest)) {
                    free(title);
                    title = clean_label(title_rest);
                }
            }
            continue;
        }
        if (starts_with_word(line, "showData", &rest)) {
            show_data = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (!line.len || line.data[0] != '"') {
            builder_fail(&b, "Expected a quoted slice label");
            goto done;
        }
        {
            size_t close = find_char(line, '"', 1);
            View remainder;
            float value = 0.0f;
            char *label;
            if (close == SIZE_MAX) {
                builder_fail(&b, "Unterminated slice label");
                goto done;
            }
            label = clean_label(view_substr(line, 1, close - 1));
            remainder = trim_view(view_after(line, close + 1));
            if (!label) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            if (!remainder.len || remainder.data[0] != ':') {
                free(label);
                builder_fail(&b, "Expected : after slice label");
                goto done;
            }
            remainder = trim_view(view_after(remainder, 1));
            if (!parse_float(remainder, &value)) {
                free(label);
                builder_fail(&b, "Bad slice value");
                goto done;
            }
            if (value < 0.0f) {
                free(label);
                builder_fail(&b, "Negative slice value");
                goto done;
            }
            if (!check_item_limit(&b, labels.len + 1) ||
                !tinta_vec_push(&labels, &label) || !tinta_vec_push(&values, &value)) {
                free(label);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
    }
    for (i = 0; i < values.len; i++) total += TINTA_VEC_AT(float, values, i);
    if (!labels.len || total <= 0.0f) {
        builder_fail(&b, "No slice data");
        goto done;
    }
    radius = 105.0f * b.scale;
    y = 4.0f * b.scale;
    for (i = 0; i < labels.len; i++) {
        char *label = TINTA_VEC_AT(char *, labels, i);
        TintaStr8 display;
        TintaMermaidExtSize size;
        if (!tinta_str8_init(&display) ||
            !tinta_str8_append(&display, label, strlen(label))) {
            tinta_str8_destroy(&display);
            builder_fail(&b, "Out of memory");
            goto done;
        }
        if (show_data) {
            float rounded = floorf(TINTA_VEC_AT(float, values, i) * 100.0f + 0.5f) /
                            100.0f;
            char buffer[48];
            if (rounded == floorf(rounded)) {
                snprintf(buffer, sizeof(buffer), " (%d)", (int)rounded);
            } else {
                snprintf(buffer, sizeof(buffer), " (%.2f)", rounded);
            }
            if (!tinta_str8_append(&display, buffer, strlen(buffer))) {
                tinta_str8_destroy(&display);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
        size = measure_text(&b, display.data, &legend_style, 0.0f);
        legend_width = maxf(legend_width, size.w + (12.0f + 10.0f) * b.scale);
        if (!tinta_vec_push(&legend_labels, &display.data) ||
            !tinta_vec_push(&legend_sizes, &size)) {
            tinta_str8_destroy(&display);
            builder_fail(&b, "Out of memory");
            goto done;
        }
        memset(&display, 0, sizeof(display));
    }
    diagram_width = radius * 2.0f + 30.0f * b.scale + legend_width + 8.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidExtSize title_size = measure_text(&b, title, &title_style, 0.0f);
        TintaMermaidPrim text = prim_zero();
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = title_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.x1 = 0; text.y1 = y; text.x2 = diagram_width; text.y2 = y + title_size.h;
        if (!prim_set_text(&text, title) || !push_prim(&b, &text)) goto done;
        y += title_size.h + 12.0f * b.scale;
    }
    center_x = radius + 4.0f * b.scale;
    center_y = y + radius;
    angle = -EXT_PI * 0.5f;
    for (i = 0; i < labels.len; i++) {
        float sweep = TINTA_VEC_AT(float, values, i) / total * EXT_PI * 2.0f;
        float fraction = TINTA_VEC_AT(float, values, i) / total;
        TintaMermaidPrim slice = prim_zero();
        slice.type = TINTA_MERMAID_PRIM_SLICE;
        slice.x1 = center_x;
        slice.y1 = center_y;
        slice.radius = radius;
        slice.a0 = angle;
        slice.a1 = angle + sweep;
        slice.fill = TINTA_MERMAID_ROLE_SERIES;
        slice.series_index = (int)i;
        slice.stroke = TINTA_MERMAID_ROLE_BACKGROUND;
        slice.stroke_width = 2.0f * b.scale;
        if (!push_prim(&b, &slice)) goto done;
        if (fraction >= 0.04f) {
            char buffer[16];
            float middle = angle + sweep * 0.5f;
            float label_r = radius * 0.62f;
            float lx = center_x + label_r * cosf(middle);
            float ly = center_y + label_r * sinf(middle);
            TintaMermaidPrim text = prim_zero();
            snprintf(buffer, sizeof(buffer), "%d%%",
                     (int)floorf(fraction * 100.0f + 0.5f));
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = slice_style;
            text.fill = TINTA_MERMAID_ROLE_BACKGROUND;
            text.x1 = lx - 24.0f * b.scale;
            text.y1 = ly - 10.0f * b.scale;
            text.x2 = lx + 24.0f * b.scale;
            text.y2 = ly + 10.0f * b.scale;
            if (!prim_set_text(&text, buffer) || !push_prim(&b, &text)) goto done;
        }
        angle += sweep;
    }
    for (i = 0; i < legend_sizes.len; i++) {
        legend_row_h = maxf(legend_row_h, TINTA_VEC_AT(TintaMermaidExtSize, legend_sizes, i).h);
    }
    legend_row_h = maxf(legend_row_h, 12.0f * b.scale);
    legend_h = (float)labels.len * legend_row_h +
               (labels.len ? (float)(labels.len - 1) * 8.0f * b.scale : 0.0f);
    legend_x = center_x + radius + 30.0f * b.scale;
    legend_y = center_y - legend_h * 0.5f;
    for (i = 0; i < labels.len; i++) {
        float row_top = legend_y + (float)i * (legend_row_h + 8.0f * b.scale);
        TintaMermaidPrim swatch = prim_zero();
        TintaMermaidPrim text = prim_zero();
        swatch.type = TINTA_MERMAID_PRIM_ROUNDRECT;
        swatch.radius = 3.0f * b.scale;
        swatch.x1 = legend_x;
        swatch.y1 = row_top + (legend_row_h - 12.0f * b.scale) * 0.5f;
        swatch.x2 = legend_x + 12.0f * b.scale;
        swatch.y2 = swatch.y1 + 12.0f * b.scale;
        swatch.fill = TINTA_MERMAID_ROLE_SERIES;
        swatch.series_index = (int)i;
        if (!push_prim(&b, &swatch)) goto done;
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = legend_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.align_h = -1;
        text.x1 = legend_x + (12.0f + 10.0f) * b.scale;
        text.y1 = row_top;
        text.x2 = legend_x + legend_width + 8.0f * b.scale;
        text.y2 = row_top + legend_row_h;
        if (!prim_set_text(&text, TINTA_VEC_AT(char *, legend_labels, i)) ||
            !push_prim(&b, &text)) goto done;
    }
    {
        TintaMermaidBuilt built = builder_finish(
            &b, diagram_width,
            maxf(center_y + radius, legend_y + legend_h) + 8.0f * scale);
        free(title);
        free_string_vec(&labels);
        tinta_vec_destroy(&values);
        free_string_vec(&legend_labels);
        tinta_vec_destroy(&legend_sizes);
        tinta_vec_destroy(&lines);
        return built;
    }
done:
    free(title);
    free_string_vec(&labels);
    tinta_vec_destroy(&values);
    free_string_vec(&legend_labels);
    tinta_vec_destroy(&legend_sizes);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

/* -------------------------------------------------------------------------- */
/* Sequence                                                                   */
/* -------------------------------------------------------------------------- */

typedef enum SeqEventType {
    SEQ_MSG, SEQ_NOTE, SEQ_FRAME_OPEN, SEQ_FRAME_DIV, SEQ_FRAME_CLOSE,
    SEQ_ACTIVATE, SEQ_DEACTIVATE
} SeqEventType;

typedef enum SeqArrowLine { SEQ_SOLID, SEQ_DASHED } SeqArrowLine;
typedef enum SeqArrowHead { SEQ_FILLED, SEQ_OPEN, SEQ_CROSS, SEQ_NONE_HEAD } SeqArrowHead;
typedef enum SeqNotePos { SEQ_OVER, SEQ_LEFT, SEQ_RIGHT } SeqNotePos;

typedef struct SeqParticipant {
    char *id;
    char *label;
    TintaMermaidExtSize header;
    float center;
} SeqParticipant;

typedef struct SeqEvent {
    SeqEventType type;
    size_t from;
    size_t to;
    char *text;
    SeqArrowLine line;
    SeqArrowHead head;
    bool activate_target;
    bool deactivate_source;
    SeqNotePos note_pos;
    char *frame_keyword;
    TintaMermaidExtSize text_size;
    int number;
} SeqEvent;

typedef struct SeqDivider {
    float y;
    char *label;
} SeqDivider;

typedef struct SeqFrame {
    size_t open_event;
    float top, label_bottom, bottom;
    size_t min_col, max_col;
    float extra_left, extra_right;
    int depth;
    TintaVec dividers;
    char *keyword;
    char *label;
    TintaMermaidExtSize label_size;
    TintaMermaidExtSize keyword_size;
} SeqFrame;

typedef struct SeqAct {
    size_t participant;
    int level;
    float top, bottom;
} SeqAct;

static bool parse_seq_arrow(View text, size_t *position, SeqArrowLine *line,
                            SeqArrowHead *head, bool *activate, bool *deactivate) {
    static const struct {
        const char *token;
        SeqArrowLine line;
        SeqArrowHead head;
    } patterns[] = {
        {"-->>", SEQ_DASHED, SEQ_FILLED},
        {"--)", SEQ_DASHED, SEQ_OPEN},
        {"--x", SEQ_DASHED, SEQ_CROSS},
        {"-->", SEQ_DASHED, SEQ_NONE_HEAD},
        {"->>", SEQ_SOLID, SEQ_FILLED},
        {"-)", SEQ_SOLID, SEQ_OPEN},
        {"-x", SEQ_SOLID, SEQ_CROSS},
        {"->", SEQ_SOLID, SEQ_NONE_HEAD}
    };
    size_t i;
    for (i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        size_t n = strlen(patterns[i].token);
        if (text.len - *position >= n &&
            memcmp(text.data + *position, patterns[i].token, n) == 0) {
            *position += n;
            *line = patterns[i].line;
            *head = patterns[i].head;
            *activate = false;
            *deactivate = false;
            if (*position < text.len && text.data[*position] == '+') {
                *activate = true;
                (*position)++;
            } else if (*position < text.len && text.data[*position] == '-') {
                *deactivate = true;
                (*position)++;
            }
            return true;
        }
    }
    return false;
}

static size_t seq_ensure(TintaVec *parts, TintaStringMap *ids, View id, View label,
                         ExtBuilder *b) {
    size_t found;
    SeqParticipant p;
    if (tinta_map_get(ids, id.data, id.len, &found)) {
        if (label.len) {
            free(TINTA_VEC_AT(SeqParticipant, *parts, found).label);
            TINTA_VEC_AT(SeqParticipant, *parts, found).label = clean_label(label);
        }
        return found;
    }
    if (!check_item_limit(b, parts->len + 1)) return SIZE_MAX;
    memset(&p, 0, sizeof(p));
    p.id = dup_view(id);
    p.label = clean_label(label.len ? label : id);
    if (!p.id || !p.label || !tinta_vec_push(parts, &p) ||
        !tinta_map_set(ids, id.data, id.len, parts->len - 1)) {
        free(p.id);
        free(p.label);
        builder_fail(b, "Out of memory");
        return SIZE_MAX;
    }
    return parts->len - 1;
}

static void seq_parts_destroy(TintaVec *parts) {
    size_t i;
    for (i = 0; i < parts->len; i++) {
        SeqParticipant *p = TINTA_VEC_PTR(SeqParticipant, *parts, i);
        free(p->id);
        free(p->label);
    }
    tinta_vec_destroy(parts);
}

static void seq_events_destroy(TintaVec *events) {
    size_t i;
    for (i = 0; i < events->len; i++) {
        SeqEvent *e = TINTA_VEC_PTR(SeqEvent, *events, i);
        free(e->text);
        free(e->frame_keyword);
    }
    tinta_vec_destroy(events);
}

static void seq_frames_destroy(TintaVec *frames) {
    size_t i, j;
    for (i = 0; i < frames->len; i++) {
        SeqFrame *f = TINTA_VEC_PTR(SeqFrame, *frames, i);
        for (j = 0; j < f->dividers.len; j++) {
            free(TINTA_VEC_AT(SeqDivider, f->dividers, j).label);
        }
        tinta_vec_destroy(&f->dividers);
        free(f->keyword);
        free(f->label);
    }
    tinta_vec_destroy(frames);
}

static TintaMermaidBuilt build_sequence(const char *source, size_t length,
                                        TintaMermaidMeasureFn measure, void *ctx,
                                        float scale) {
    ExtBuilder b;
    TintaVec lines, parts, events, frame_stack, closed_frames, open_acts, closed_acts;
    TintaStringMap part_ids;
    char *title = NULL;
    bool autonumber = false;
    int message_number = 0;
    int frame_depth = 0;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle header_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle text_style = style_make(1.0f, false, false, false);
    TintaMermaidTextStyle frame_kw_style = style_make(0.9f, true, false, false);
    TintaMermaidTextStyle frame_lb_style = style_make(0.9f, false, true, false);
    float header_h = 0.0f;
    size_t count;
    float *gaps = NULL;
    float left_extra = 0.0f, right_extra = 0.0f;
    int max_depth = 0, depth_now = 0;
    float frame_reserve, x, last_half, diagram_width, y, header_top, header_bottom;
    int *act_depth = NULL;
    float lifeline_bottom;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&parts, sizeof(SeqParticipant));
    tinta_vec_init(&events, sizeof(SeqEvent));
    tinta_vec_init(&frame_stack, sizeof(SeqFrame));
    tinta_vec_init(&closed_frames, sizeof(SeqFrame));
    tinta_vec_init(&open_acts, sizeof(SeqAct));
    tinta_vec_init(&closed_acts, sizeof(SeqAct));
    tinta_map_init(&part_ids);
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "sequenceDiagram", NULL)) {
                builder_fail(&b, "Expected sequenceDiagram header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "participant", &rest) ||
            starts_with_word(line, "actor", &rest)) {
            size_t as_pos = SIZE_MAX;
            size_t k;
            for (k = 0; k + 4 <= rest.len; k++) {
                if (memcmp(rest.data + k, " as ", 4) == 0 ||
                    memcmp(rest.data + k, " AS ", 4) == 0) {
                    as_pos = k;
                    break;
                }
            }
            if (as_pos == SIZE_MAX) {
                if (seq_ensure(&parts, &part_ids, trim_view(rest), view_make("", 0),
                               &b) == SIZE_MAX)
                    goto done;
            } else if (seq_ensure(&parts, &part_ids, trim_view(view_substr(rest, 0, as_pos)),
                                  trim_view(view_after(rest, as_pos + 4)), &b) == SIZE_MAX) {
                goto done;
            }
            continue;
        }
        if (starts_with_word(line, "autonumber", &rest)) {
            autonumber = !starts_with_word(rest, "off", NULL);
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "link", &rest) || starts_with_word(line, "links", &rest) ||
            starts_with_word(line, "box", &rest)) {
            continue;
        }
        if (starts_with_word(line, "end", NULL) && frame_depth == 0 && line.len == 3) {
            continue;
        }
        if (starts_with_word(line, "activate", &rest) ||
            starts_with_word(line, "deactivate", &rest)) {
            SeqEvent ev;
            size_t idx;
            memset(&ev, 0, sizeof(ev));
            ev.type = starts_with_word(line, "activate", NULL) ? SEQ_ACTIVATE : SEQ_DEACTIVATE;
            idx = seq_ensure(&parts, &part_ids, trim_view(rest), view_make("", 0), &b);
            if (idx == SIZE_MAX) goto done;
            ev.from = idx;
            if (!tinta_vec_push(&events, &ev)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        if (starts_with_word(line, "note", &rest)) {
            SeqEvent ev;
            View spec = rest;
            size_t colon, comma;
            View targets;
            memset(&ev, 0, sizeof(ev));
            ev.type = SEQ_NOTE;
            if (starts_with_word(spec, "over", &spec)) ev.note_pos = SEQ_OVER;
            else if (starts_with_word(spec, "left", &spec)) {
                starts_with_word(spec, "of", &spec);
                ev.note_pos = SEQ_LEFT;
            } else if (starts_with_word(spec, "right", &spec)) {
                starts_with_word(spec, "of", &spec);
                ev.note_pos = SEQ_RIGHT;
            } else {
                builder_fail(&b, "Unsupported note position");
                goto done;
            }
            colon = find_char(spec, ':', 0);
            if (colon == SIZE_MAX) {
                builder_fail(&b, "Note without text");
                goto done;
            }
            targets = trim_view(view_substr(spec, 0, colon));
            ev.text = clean_label(trim_view(view_after(spec, colon + 1)));
            comma = find_char(targets, ',', 0);
            if (comma == SIZE_MAX) {
                ev.from = seq_ensure(&parts, &part_ids, targets, view_make("", 0), &b);
                ev.to = ev.from;
            } else {
                ev.from = seq_ensure(&parts, &part_ids, trim_view(view_substr(targets, 0, comma)),
                                     view_make("", 0), &b);
                ev.to = seq_ensure(&parts, &part_ids, trim_view(view_after(targets, comma + 1)),
                                   view_make("", 0), &b);
                if (ev.from != SIZE_MAX && ev.to != SIZE_MAX && ev.from > ev.to) {
                    size_t tmp = ev.from;
                    ev.from = ev.to;
                    ev.to = tmp;
                }
            }
            if (ev.from == SIZE_MAX || ev.to == SIZE_MAX) {
                free(ev.text);
                goto done;
            }
            if (!tinta_vec_push(&events, &ev)) {
                free(ev.text);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        {
            static const char *k_frames[] = {"loop", "alt", "opt", "par", "critical",
                                             "break", "rect"};
            static const char *k_divs[] = {"else", "and", "option"};
            View frame_rest;
            size_t f;
            bool matched = false;
            for (f = 0; f < sizeof(k_frames) / sizeof(k_frames[0]); f++) {
                if (starts_with_word(line, k_frames[f], &frame_rest)) {
                    SeqEvent ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.type = SEQ_FRAME_OPEN;
                    ev.frame_keyword = dup_cstr(k_frames[f]);
                    ev.text = strcmp(k_frames[f], "rect") == 0 ? dup_cstr("")
                                                               : clean_label(frame_rest);
                    if (!ev.frame_keyword || !ev.text || !tinta_vec_push(&events, &ev)) {
                        free(ev.frame_keyword);
                        free(ev.text);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                    frame_depth++;
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
            for (f = 0; f < sizeof(k_divs) / sizeof(k_divs[0]); f++) {
                if (starts_with_word(line, k_divs[f], &frame_rest)) {
                    SeqEvent ev;
                    if (frame_depth == 0) {
                        builder_fail(&b, "Divider outside a frame");
                        goto done;
                    }
                    memset(&ev, 0, sizeof(ev));
                    ev.type = SEQ_FRAME_DIV;
                    ev.frame_keyword = dup_cstr(k_divs[f]);
                    ev.text = clean_label(frame_rest);
                    if (!ev.frame_keyword || !ev.text || !tinta_vec_push(&events, &ev)) {
                        free(ev.frame_keyword);
                        free(ev.text);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
            if (starts_with_word(line, "end", NULL)) {
                SeqEvent ev;
                if (frame_depth == 0) {
                    builder_fail(&b, "end without an open frame");
                    goto done;
                }
                memset(&ev, 0, sizeof(ev));
                ev.type = SEQ_FRAME_CLOSE;
                if (!tinta_vec_push(&events, &ev)) {
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                frame_depth--;
                continue;
            }
        }
        {
            size_t arrow_pos = SIZE_MAX;
            size_t probe = 0;
            SeqArrowLine arrow_line = SEQ_SOLID;
            SeqArrowHead arrow_head = SEQ_FILLED;
            bool activate = false, deactivate = false;
            size_t k;
            View from_id, after, to_id, text;
            SeqEvent ev;
            for (k = 0; k < line.len; k++) {
                if (line.data[k] != '-') continue;
                probe = k;
                if (parse_seq_arrow(line, &probe, &arrow_line, &arrow_head, &activate,
                                    &deactivate)) {
                    arrow_pos = k;
                    break;
                }
            }
            if (arrow_pos == SIZE_MAX || arrow_pos == 0) {
                builder_fail(&b, "Unsupported sequence statement");
                goto done;
            }
            from_id = trim_view(view_substr(line, 0, arrow_pos));
            after = view_after(line, probe);
            {
                size_t colon = find_char(after, ':', 0);
                if (colon != SIZE_MAX) {
                    to_id = trim_view(view_substr(after, 0, colon));
                    text = trim_view(view_after(after, colon + 1));
                } else {
                    to_id = trim_view(after);
                    text = view_make("", 0);
                }
            }
            if (!from_id.len || !to_id.len) {
                builder_fail(&b, "Message needs two participants");
                goto done;
            }
            memset(&ev, 0, sizeof(ev));
            ev.type = SEQ_MSG;
            ev.from = seq_ensure(&parts, &part_ids, from_id, view_make("", 0), &b);
            ev.to = seq_ensure(&parts, &part_ids, to_id, view_make("", 0), &b);
            ev.text = clean_label(text);
            ev.line = arrow_line;
            ev.head = arrow_head;
            ev.activate_target = activate;
            ev.deactivate_source = deactivate;
            if (ev.from == SIZE_MAX || ev.to == SIZE_MAX || !ev.text) goto done;
            if (autonumber) ev.number = ++message_number;
            if (!tinta_vec_push(&events, &ev)) {
                free(ev.text);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
    }
    if (!parts.len) {
        builder_fail(&b, "No participants");
        goto done;
    }
    for (i = 0; i < parts.len; i++) {
        SeqParticipant *p = TINTA_VEC_PTR(SeqParticipant, parts, i);
        TintaMermaidExtSize measured = measure_text(&b, p->label, &header_style, 0.0f);
        p->header.w = maxf(64.0f * b.scale, measured.w + 14.0f * 2.0f * b.scale);
        p->header.h = measured.h + 9.0f * 2.0f * b.scale;
        header_h = maxf(header_h, p->header.h);
    }
    for (i = 0; i < events.len; i++) {
        SeqEvent *ev = TINTA_VEC_PTR(SeqEvent, events, i);
        if (ev->type == SEQ_MSG) {
            if (ev->number > 0) {
                char buffer[32];
                TintaStr8 display;
                snprintf(buffer, sizeof(buffer), "%d. ", ev->number);
                if (!tinta_str8_init(&display) ||
                    !tinta_str8_append(&display, buffer, strlen(buffer)) ||
                    !tinta_str8_append(&display, ev->text, strlen(ev->text))) {
                    tinta_str8_destroy(&display);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                free(ev->text);
                ev->text = display.data;
            }
            if (ev->text && ev->text[0]) {
                ev->text_size = measure_text(&b, ev->text, &text_style, 0.0f);
            }
        } else if (ev->type == SEQ_NOTE) {
            TintaMermaidExtSize measured =
                measure_text(&b, ev->text, &text_style, 220.0f * b.scale);
            ev->text_size.w = measured.w + 10.0f * 2.0f * b.scale;
            ev->text_size.h = measured.h + 6.0f * 2.0f * b.scale;
        }
    }
    count = parts.len;
    gaps = (float *)calloc(count > 0 ? count - 1 : 1, sizeof(float));
    if (!gaps) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i + 1 < count; i++) gaps[i] = 46.0f * b.scale;
    {
        /* require_span */
#define SEQ_REQUIRE(a, b, needed)                                                 \
        do {                                                                      \
            size_t _a = (a), _b = (b);                                            \
            float _need = (needed), _cur = 0.0f;                                  \
            size_t _i;                                                            \
            if (_a != _b) {                                                       \
                if (_a > _b) { size_t _t = _a; _a = _b; _b = _t; }                \
                for (_i = _a; _i < _b; _i++) _cur += gaps[_i];                    \
                if (_cur < _need) {                                               \
                    float _add = (_need - _cur) / (float)(_b - _a);               \
                    for (_i = _a; _i < _b; _i++) gaps[_i] += _add;                \
                }                                                                 \
            }                                                                     \
        } while (0)
        for (i = 0; i + 1 < count; i++) {
            SEQ_REQUIRE(i, i + 1,
                        TINTA_VEC_AT(SeqParticipant, parts, i).header.w * 0.5f +
                            TINTA_VEC_AT(SeqParticipant, parts, i + 1).header.w * 0.5f +
                            46.0f * b.scale * 0.5f);
        }
        for (i = 0; i < events.len; i++) {
            SeqEvent *ev = TINTA_VEC_PTR(SeqEvent, events, i);
            if (ev->type == SEQ_MSG) {
                if (ev->from == ev->to) {
                    float needed = 36.0f * b.scale + ev->text_size.w + 10.0f * b.scale;
                    if (ev->from + 1 < count) SEQ_REQUIRE(ev->from, ev->from + 1, needed);
                    else right_extra = maxf(right_extra, needed);
                } else {
                    SEQ_REQUIRE(ev->from, ev->to, ev->text_size.w + 20.0f * b.scale);
                }
            } else if (ev->type == SEQ_NOTE) {
                if (ev->note_pos == SEQ_OVER) {
                    if (ev->from == ev->to) {
                        float half = ev->text_size.w * 0.5f;
                        if (ev->from > 0) SEQ_REQUIRE(ev->from - 1, ev->from, half);
                        else left_extra = maxf(left_extra, half);
                        if (ev->from + 1 < count) SEQ_REQUIRE(ev->from, ev->from + 1, half);
                        else right_extra = maxf(right_extra, half);
                    } else {
                        SEQ_REQUIRE(ev->from, ev->to, ev->text_size.w - 2.0f * 12.0f * b.scale);
                    }
                } else if (ev->note_pos == SEQ_LEFT) {
                    float needed = ev->text_size.w + 12.0f * b.scale;
                    if (ev->from > 0) SEQ_REQUIRE(ev->from - 1, ev->from, needed);
                    else left_extra = maxf(left_extra, needed);
                } else {
                    float needed = ev->text_size.w + 12.0f * b.scale;
                    if (ev->from + 1 < count) SEQ_REQUIRE(ev->from, ev->from + 1, needed);
                    else right_extra = maxf(right_extra, needed);
                }
            }
        }
#undef SEQ_REQUIRE
    }
    for (i = 0; i < events.len; i++) {
        SeqEvent *ev = TINTA_VEC_PTR(SeqEvent, events, i);
        if (ev->type == SEQ_FRAME_OPEN) {
            depth_now++;
            if (depth_now > max_depth) max_depth = depth_now;
        } else if (ev->type == SEQ_FRAME_CLOSE) {
            depth_now--;
        }
    }
    frame_reserve = (float)max_depth * 10.0f * b.scale + (max_depth > 0 ? 4.0f * b.scale : 0.0f);
    x = 6.0f * b.scale + left_extra +
        TINTA_VEC_AT(SeqParticipant, parts, 0).header.w * 0.5f + frame_reserve;
    for (i = 0; i < count; i++) {
        TINTA_VEC_AT(SeqParticipant, parts, i).center = x;
        if (i + 1 < count) x += gaps[i];
    }
    last_half = TINTA_VEC_AT(SeqParticipant, parts, count - 1).header.w * 0.5f;
    diagram_width = TINTA_VEC_AT(SeqParticipant, parts, count - 1).center + last_half +
                    right_extra + frame_reserve + 6.0f * b.scale;
    y = 6.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
        TintaMermaidExtSize title_size = measure_text(&b, title, &title_style, 0.0f);
        TintaMermaidPrim text = prim_zero();
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = title_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.x1 = 0; text.y1 = y; text.x2 = diagram_width; text.y2 = y + title_size.h;
        if (!prim_set_text(&text, title) || !push_prim(&b, &text)) goto done;
        y += title_size.h + 10.0f * b.scale;
    }
    header_top = y;
    header_bottom = y + header_h;
    for (i = 0; i < count; i++) {
        SeqParticipant *p = TINTA_VEC_PTR(SeqParticipant, parts, i);
        TintaMermaidPrim box = prim_zero();
        TintaMermaidPrim text = prim_zero();
        box.type = TINTA_MERMAID_PRIM_ROUNDRECT;
        box.radius = 6.0f * b.scale;
        box.x1 = p->center - p->header.w * 0.5f;
        box.x2 = p->center + p->header.w * 0.5f;
        box.y1 = header_top;
        box.y2 = header_top + header_h;
        box.fill = TINTA_MERMAID_ROLE_FILL;
        box.stroke = TINTA_MERMAID_ROLE_STROKE;
        box.stroke_width = 1.5f * b.scale;
        if (!push_prim(&b, &box)) goto done;
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = header_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.x1 = box.x1; text.y1 = box.y1; text.x2 = box.x2; text.y2 = box.y2;
        if (!prim_set_text(&text, p->label) || !push_prim(&b, &text)) goto done;
    }
    y = header_bottom + 14.0f * b.scale;
    act_depth = (int *)calloc(count, sizeof(int));
    if (!act_depth) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < events.len && !b.failed; i++) {
        SeqEvent *ev = TINTA_VEC_PTR(SeqEvent, events, i);
        if (ev->type == SEQ_ACTIVATE) {
            SeqAct span;
            act_depth[ev->from]++;
            memset(&span, 0, sizeof(span));
            span.participant = ev->from;
            span.level = act_depth[ev->from];
            span.top = y;
            tinta_vec_push(&open_acts, &span);
        } else if (ev->type == SEQ_DEACTIVATE) {
            size_t a;
            for (a = open_acts.len; a-- > 0;) {
                SeqAct *span = TINTA_VEC_PTR(SeqAct, open_acts, a);
                if (span->participant == ev->from && span->level == act_depth[ev->from]) {
                    span->bottom = y;
                    tinta_vec_push(&closed_acts, span);
                    memmove(TINTA_VEC_PTR(SeqAct, open_acts, a),
                            TINTA_VEC_PTR(SeqAct, open_acts, a + 1),
                            (open_acts.len - a - 1) * sizeof(SeqAct));
                    open_acts.len--;
                    act_depth[ev->from]--;
                    break;
                }
            }
        } else if (ev->type == SEQ_FRAME_OPEN) {
            SeqFrame frame;
            float label_h;
            memset(&frame, 0, sizeof(frame));
            tinta_vec_init(&frame.dividers, sizeof(SeqDivider));
            frame.keyword = dup_cstr(ev->frame_keyword);
            frame.label = dup_cstr(ev->text ? ev->text : "");
            frame.top = y;
            frame.depth = (int)frame_stack.len;
            frame.min_col = SIZE_MAX;
            frame.keyword_size = measure_text(&b, frame.keyword, &frame_kw_style, 0.0f);
            if (frame.label && frame.label[0]) {
                TintaStr8 wrapped;
                if (tinta_str8_init(&wrapped) && tinta_str8_append_char(&wrapped, '[') &&
                    tinta_str8_append(&wrapped, frame.label, strlen(frame.label)) &&
                    tinta_str8_append_char(&wrapped, ']')) {
                    frame.label_size = measure_text(&b, wrapped.data, &frame_lb_style, 0.0f);
                }
                tinta_str8_destroy(&wrapped);
            }
            label_h = maxf(frame.keyword_size.h, frame.label_size.h) + 4.0f * 2.0f * b.scale;
            frame.label_bottom = y + label_h;
            tinta_vec_push(&frame_stack, &frame);
            y += label_h + 8.0f * b.scale;
        } else if (ev->type == SEQ_FRAME_DIV) {
            SeqDivider div;
            TintaStr8 label;
            if (!frame_stack.len) continue;
            y += 4.0f * b.scale;
            tinta_str8_init(&label);
            if (ev->text && ev->text[0]) {
                tinta_str8_append_char(&label, '[');
                tinta_str8_append(&label, ev->text, strlen(ev->text));
                tinta_str8_append_char(&label, ']');
            } else {
                tinta_str8_append(&label, ev->frame_keyword, strlen(ev->frame_keyword));
            }
            memset(&div, 0, sizeof(div));
            div.y = y;
            div.label = label.data;
            tinta_vec_push(&TINTA_VEC_PTR(SeqFrame, frame_stack, frame_stack.len - 1)->dividers,
                           &div);
            y += measure_text(&b, div.label, &frame_lb_style, 0.0f).h + 10.0f * b.scale;
        } else if (ev->type == SEQ_FRAME_CLOSE) {
            SeqFrame frame;
            if (!frame_stack.len) continue;
            frame = TINTA_VEC_AT(SeqFrame, frame_stack, frame_stack.len - 1);
            frame_stack.len--;
            y += 6.0f * b.scale;
            if (frame.min_col == SIZE_MAX) {
                frame.min_col = 0;
                frame.max_col = count - 1;
            }
            frame.bottom = y;
            if (frame_stack.len) {
                size_t o;
                for (o = 0; o < frame_stack.len; o++) {
                    SeqFrame *outer = TINTA_VEC_PTR(SeqFrame, frame_stack, o);
                    if (frame.min_col < outer->min_col) outer->min_col = frame.min_col;
                    if (frame.max_col > outer->max_col) outer->max_col = frame.max_col;
                }
            }
            tinta_vec_push(&closed_frames, &frame);
            y += 10.0f * b.scale;
        } else if (ev->type == SEQ_NOTE) {
            float left, right;
            TintaMermaidPrim box = prim_zero();
            TintaMermaidPrim text = prim_zero();
            size_t f;
            float oh_l = ev->note_pos == SEQ_LEFT
                             ? ev->text_size.w + 8.0f * b.scale
                             : (ev->note_pos == SEQ_OVER && ev->from == ev->to
                                    ? ev->text_size.w * 0.5f
                                    : 0.0f);
            float oh_r = ev->note_pos == SEQ_RIGHT
                             ? ev->text_size.w + 8.0f * b.scale
                             : (ev->note_pos == SEQ_OVER && ev->from == ev->to
                                    ? ev->text_size.w * 0.5f
                                    : 0.0f);
            for (f = 0; f < frame_stack.len; f++) {
                SeqFrame *fr = TINTA_VEC_PTR(SeqFrame, frame_stack, f);
                size_t mn = ev->from < ev->to ? ev->from : ev->to;
                size_t mx = ev->from > ev->to ? ev->from : ev->to;
                if (mn < fr->min_col) fr->min_col = mn;
                if (mx > fr->max_col) fr->max_col = mx;
                fr->extra_left = maxf(fr->extra_left, oh_l);
                fr->extra_right = maxf(fr->extra_right, oh_r);
            }
            if (ev->note_pos == SEQ_OVER) {
                left = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center -
                       (ev->from == ev->to ? ev->text_size.w * 0.5f : 12.0f * b.scale);
                right = TINTA_VEC_AT(SeqParticipant, parts, ev->to).center +
                        (ev->from == ev->to ? ev->text_size.w * 0.5f : 12.0f * b.scale);
                if (right - left < ev->text_size.w) {
                    float mid = (left + right) * 0.5f;
                    left = mid - ev->text_size.w * 0.5f;
                    right = mid + ev->text_size.w * 0.5f;
                }
            } else if (ev->note_pos == SEQ_LEFT) {
                right = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center - 8.0f * b.scale;
                left = right - ev->text_size.w;
            } else {
                left = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center + 8.0f * b.scale;
                right = left + ev->text_size.w;
            }
            box.type = TINTA_MERMAID_PRIM_RECT;
            box.x1 = left; box.y1 = y; box.x2 = right; box.y2 = y + ev->text_size.h;
            box.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
            box.stroke = TINTA_MERMAID_ROLE_STROKE;
            box.stroke_width = 1.0f * b.scale;
            if (!push_prim(&b, &box)) goto done;
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = text_style;
            text.fill = TINTA_MERMAID_ROLE_TEXT;
            text.x1 = left + 10.0f * b.scale;
            text.y1 = y + 6.0f * b.scale;
            text.x2 = right - 10.0f * b.scale;
            text.y2 = y + ev->text_size.h - 6.0f * b.scale;
            if (!prim_set_text(&text, ev->text) || !push_prim(&b, &text)) goto done;
            y += ev->text_size.h + 16.0f * b.scale;
        } else if (ev->type == SEQ_MSG) {
            size_t f;
            float self_oh = ev->from == ev->to
                                ? 36.0f * b.scale + ev->text_size.w + 16.0f * b.scale
                                : 0.0f;
            float text_h = ev->text && ev->text[0] ? ev->text_size.h : 0.0f;
            for (f = 0; f < frame_stack.len; f++) {
                SeqFrame *fr = TINTA_VEC_PTR(SeqFrame, frame_stack, f);
                size_t mn = ev->from < ev->to ? ev->from : ev->to;
                size_t mx = ev->from > ev->to ? ev->from : ev->to;
                if (mn < fr->min_col) fr->min_col = mn;
                if (mx > fr->max_col) fr->max_col = mx;
                fr->extra_right = maxf(fr->extra_right, self_oh);
            }
            if (ev->from == ev->to) {
                float line_x = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center;
                float loop_right;
                float top_y, bottom_y;
                if (act_depth[ev->from] > 0) {
                    line_x += (float)(act_depth[ev->from] - 1) * 5.0f * b.scale +
                              9.0f * 0.5f * b.scale;
                }
                loop_right = line_x + 36.0f * b.scale;
                top_y = y + text_h * 0.5f;
                bottom_y = top_y + 14.0f * b.scale;
                if (ev->activate_target) {
                    SeqAct span;
                    act_depth[ev->from]++;
                    memset(&span, 0, sizeof(span));
                    span.participant = ev->from;
                    span.level = act_depth[ev->from];
                    span.top = bottom_y;
                    tinta_vec_push(&open_acts, &span);
                }
                if (ev->text && ev->text[0]) {
                    TintaMermaidPrim text = prim_zero();
                    text.type = TINTA_MERMAID_PRIM_TEXT;
                    text.style = text_style;
                    text.fill = TINTA_MERMAID_ROLE_TEXT;
                    text.align_h = -1;
                    text.x1 = loop_right + 6.0f * b.scale;
                    text.y1 = y;
                    text.x2 = loop_right + 6.0f * b.scale + ev->text_size.w;
                    text.y2 = y + text_h + 14.0f * b.scale;
                    if (!prim_set_text(&text, ev->text) || !push_prim(&b, &text)) goto done;
                }
                {
                    float ax[3] = {line_x, loop_right, loop_right};
                    float ay[3] = {top_y, top_y, bottom_y};
                    float bx[3] = {loop_right, loop_right, line_x};
                    float by[3] = {top_y, bottom_y, bottom_y};
                    int s;
                    if (act_depth[ev->from] > 0) {
                        bx[2] = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center +
                                (float)(act_depth[ev->from] - 1) * 5.0f * b.scale +
                                9.0f * 0.5f * b.scale;
                    }
                    for (s = 0; s < 3; s++) {
                        TintaMermaidPrim seg = prim_zero();
                        seg.type = TINTA_MERMAID_PRIM_LINE;
                        seg.x1 = ax[s]; seg.y1 = ay[s]; seg.x2 = bx[s]; seg.y2 = by[s];
                        seg.stroke = TINTA_MERMAID_ROLE_MUTED;
                        seg.stroke_width = 1.4f * b.scale;
                        seg.dashed = ev->line == SEQ_DASHED;
                        if (s == 2) {
                            seg.arrow = ev->head == SEQ_FILLED;
                            seg.open_arrow = ev->head != SEQ_FILLED;
                        }
                        if (!push_prim(&b, &seg)) goto done;
                    }
                }
                y = bottom_y + 16.0f * b.scale;
                if (ev->deactivate_source) {
                    size_t a;
                    for (a = open_acts.len; a-- > 0;) {
                        SeqAct *span = TINTA_VEC_PTR(SeqAct, open_acts, a);
                        if (span->participant == ev->from &&
                            span->level == act_depth[ev->from]) {
                            span->bottom = y - 16.0f * b.scale * 0.5f;
                            tinta_vec_push(&closed_acts, span);
                            memmove(TINTA_VEC_PTR(SeqAct, open_acts, a),
                                    TINTA_VEC_PTR(SeqAct, open_acts, a + 1),
                                    (open_acts.len - a - 1) * sizeof(SeqAct));
                            open_acts.len--;
                            act_depth[ev->from]--;
                            break;
                        }
                    }
                }
            } else {
                bool toward_right =
                    TINTA_VEC_AT(SeqParticipant, parts, ev->to).center >
                    TINTA_VEC_AT(SeqParticipant, parts, ev->from).center;
                float line_y = y + text_h + (text_h > 0 ? 4.0f * b.scale : 4.0f * b.scale);
                float from_x = TINTA_VEC_AT(SeqParticipant, parts, ev->from).center;
                float to_x = TINTA_VEC_AT(SeqParticipant, parts, ev->to).center;
                TintaMermaidPrim line = prim_zero();
                if (ev->activate_target) {
                    SeqAct span;
                    act_depth[ev->to]++;
                    memset(&span, 0, sizeof(span));
                    span.participant = ev->to;
                    span.level = act_depth[ev->to];
                    span.top = line_y;
                    tinta_vec_push(&open_acts, &span);
                }
                if (act_depth[ev->from] > 0) {
                    from_x += (float)(act_depth[ev->from] - 1) * 5.0f * b.scale +
                              (toward_right ? 1.0f : -1.0f) * 9.0f * 0.5f * b.scale;
                }
                if (act_depth[ev->to] > 0) {
                    to_x += (float)(act_depth[ev->to] - 1) * 5.0f * b.scale +
                            (toward_right ? -1.0f : 1.0f) * 9.0f * 0.5f * b.scale;
                }
                if (ev->text && ev->text[0]) {
                    TintaMermaidPrim text = prim_zero();
                    text.type = TINTA_MERMAID_PRIM_TEXT;
                    text.style = text_style;
                    text.fill = TINTA_MERMAID_ROLE_TEXT;
                    text.x1 = minf(from_x, to_x);
                    text.y1 = y;
                    text.x2 = maxf(from_x, to_x);
                    text.y2 = y + text_h;
                    if (!prim_set_text(&text, ev->text) || !push_prim(&b, &text)) goto done;
                }
                line.type = TINTA_MERMAID_PRIM_LINE;
                line.x1 = from_x; line.y1 = line_y; line.x2 = to_x; line.y2 = line_y;
                line.stroke = TINTA_MERMAID_ROLE_MUTED;
                line.stroke_width = 1.4f * b.scale;
                line.dashed = ev->line == SEQ_DASHED;
                line.arrow = ev->head == SEQ_FILLED;
                line.open_arrow = ev->head == SEQ_OPEN || ev->head == SEQ_CROSS;
                if (!push_prim(&b, &line)) goto done;
                if (ev->head == SEQ_CROSS) {
                    float sz = 5.0f * b.scale;
                    float cross_x = to_x + (toward_right ? -1.0f : 1.0f) * 10.0f * b.scale;
                    int c;
                    for (c = 0; c < 2; c++) {
                        TintaMermaidPrim cross = prim_zero();
                        cross.type = TINTA_MERMAID_PRIM_LINE;
                        cross.x1 = cross_x - sz;
                        cross.y1 = line_y + (c == 0 ? -sz : sz);
                        cross.x2 = cross_x + sz;
                        cross.y2 = line_y + (c == 0 ? sz : -sz);
                        cross.stroke = TINTA_MERMAID_ROLE_MUTED;
                        cross.stroke_width = 1.4f * b.scale;
                        if (!push_prim(&b, &cross)) goto done;
                    }
                }
                y = line_y + 16.0f * b.scale;
                if (ev->deactivate_source) {
                    size_t a;
                    for (a = open_acts.len; a-- > 0;) {
                        SeqAct *span = TINTA_VEC_PTR(SeqAct, open_acts, a);
                        if (span->participant == ev->from &&
                            span->level == act_depth[ev->from]) {
                            span->bottom = line_y;
                            tinta_vec_push(&closed_acts, span);
                            memmove(TINTA_VEC_PTR(SeqAct, open_acts, a),
                                    TINTA_VEC_PTR(SeqAct, open_acts, a + 1),
                                    (open_acts.len - a - 1) * sizeof(SeqAct));
                            open_acts.len--;
                            act_depth[ev->from]--;
                            break;
                        }
                    }
                }
            }
        }
    }
    while (frame_stack.len) {
        SeqFrame frame = TINTA_VEC_AT(SeqFrame, frame_stack, frame_stack.len - 1);
        frame_stack.len--;
        if (frame.min_col == SIZE_MAX) {
            frame.min_col = 0;
            frame.max_col = count - 1;
        }
        frame.bottom = y;
        tinta_vec_push(&closed_frames, &frame);
        y += 10.0f * b.scale;
    }
    while (open_acts.len) {
        SeqAct *span = TINTA_VEC_PTR(SeqAct, open_acts, open_acts.len - 1);
        span->bottom = y;
        tinta_vec_push(&closed_acts, span);
        open_acts.len--;
    }
    lifeline_bottom = y + 4.0f * b.scale;
    {
        TintaVec front;
        size_t old_count = b.prims.len;
        size_t extra = 0;
        tinta_vec_init(&front, sizeof(TintaMermaidPrim));
        for (i = 0; i < count; i++) {
            SeqParticipant *p = TINTA_VEC_PTR(SeqParticipant, parts, i);
            TintaMermaidPrim life = prim_zero();
            life.type = TINTA_MERMAID_PRIM_LINE;
            life.x1 = p->center; life.y1 = header_bottom;
            life.x2 = p->center; life.y2 = lifeline_bottom;
            life.stroke = TINTA_MERMAID_ROLE_MUTED;
            life.stroke_width = 1.0f * b.scale;
            life.dashed = true;
            tinta_vec_push(&front, &life);
            extra++;
        }
        for (i = 0; i < closed_acts.len; i++) {
            SeqAct *span = TINTA_VEC_PTR(SeqAct, closed_acts, i);
            TintaMermaidPrim bar = prim_zero();
            float center_shift = (float)(span->level - 1) * 5.0f * b.scale;
            float half = 9.0f * 0.5f * b.scale;
            bar.type = TINTA_MERMAID_PRIM_RECT;
            bar.x1 = TINTA_VEC_AT(SeqParticipant, parts, span->participant).center +
                     center_shift - half;
            bar.x2 = TINTA_VEC_AT(SeqParticipant, parts, span->participant).center +
                     center_shift + half;
            bar.y1 = span->top;
            bar.y2 = maxf(span->bottom, span->top + 8.0f * b.scale);
            bar.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
            bar.stroke = TINTA_MERMAID_ROLE_STROKE;
            bar.stroke_width = 1.0f * b.scale;
            tinta_vec_push(&front, &bar);
            extra++;
        }
        if (extra && tinta_vec_reserve(&b.prims, old_count + extra)) {
            memmove((TintaMermaidPrim *)b.prims.data + extra, b.prims.data,
                    old_count * sizeof(TintaMermaidPrim));
            memcpy(b.prims.data, front.data, extra * sizeof(TintaMermaidPrim));
            b.prims.len = old_count + extra;
        }
        tinta_vec_destroy(&front);
    }
    for (i = 0; i < closed_frames.len; i++) {
        SeqFrame *frame = TINTA_VEC_PTR(SeqFrame, closed_frames, i);
        float inset = 10.0f * b.scale +
                      (float)(max_depth - 1 - frame->depth) * 10.0f * 0.6f * b.scale;
        float left = TINTA_VEC_AT(SeqParticipant, parts, frame->min_col).center -
                     maxf(TINTA_VEC_AT(SeqParticipant, parts, frame->min_col).header.w * 0.5f,
                          frame->extra_left) -
                     inset;
        float right = TINTA_VEC_AT(SeqParticipant, parts, frame->max_col).center +
                      maxf(TINTA_VEC_AT(SeqParticipant, parts, frame->max_col).header.w * 0.5f,
                           frame->extra_right) +
                      inset;
        TintaMermaidPrim box = prim_zero();
        TintaMermaidPrim chip = prim_zero();
        TintaMermaidPrim keyword = prim_zero();
        float chip_w = frame->keyword_size.w + 8.0f * 2.0f * b.scale;
        float chip_h = frame->label_bottom - frame->top;
        size_t d;
        box.type = TINTA_MERMAID_PRIM_RECT;
        box.x1 = left; box.y1 = frame->top; box.x2 = right; box.y2 = frame->bottom;
        box.stroke = TINTA_MERMAID_ROLE_MUTED;
        box.stroke_width = 1.2f * b.scale;
        if (!push_prim(&b, &box)) goto done;
        chip.type = TINTA_MERMAID_PRIM_RECT;
        chip.x1 = left; chip.y1 = frame->top; chip.x2 = left + chip_w;
        chip.y2 = frame->top + chip_h;
        chip.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
        chip.stroke = TINTA_MERMAID_ROLE_MUTED;
        chip.stroke_width = 1.0f * b.scale;
        if (!push_prim(&b, &chip)) goto done;
        keyword.type = TINTA_MERMAID_PRIM_TEXT;
        keyword.style = frame_kw_style;
        keyword.fill = TINTA_MERMAID_ROLE_TEXT;
        keyword.x1 = chip.x1; keyword.y1 = chip.y1; keyword.x2 = chip.x2; keyword.y2 = chip.y2;
        if (!prim_set_text(&keyword, frame->keyword) || !push_prim(&b, &keyword)) goto done;
        if (frame->label && frame->label[0]) {
            TintaStr8 wrapped;
            TintaMermaidPrim label = prim_zero();
            tinta_str8_init(&wrapped);
            tinta_str8_append_char(&wrapped, '[');
            tinta_str8_append(&wrapped, frame->label, strlen(frame->label));
            tinta_str8_append_char(&wrapped, ']');
            label.type = TINTA_MERMAID_PRIM_TEXT;
            label.style = frame_lb_style;
            label.fill = TINTA_MERMAID_ROLE_MUTED;
            label.align_h = -1;
            label.x1 = chip.x2 + 8.0f * b.scale;
            label.y1 = chip.y1;
            label.x2 = right - 4.0f * b.scale;
            label.y2 = chip.y2;
            if (!prim_set_text(&label, wrapped.data) || !push_prim(&b, &label)) {
                tinta_str8_destroy(&wrapped);
                goto done;
            }
            tinta_str8_destroy(&wrapped);
        }
        for (d = 0; d < frame->dividers.len; d++) {
            SeqDivider *div = TINTA_VEC_PTR(SeqDivider, frame->dividers, d);
            TintaMermaidPrim dline = prim_zero();
            TintaMermaidPrim dlabel = prim_zero();
            dline.type = TINTA_MERMAID_PRIM_LINE;
            dline.x1 = left; dline.y1 = div->y; dline.x2 = right; dline.y2 = div->y;
            dline.stroke = TINTA_MERMAID_ROLE_MUTED;
            dline.stroke_width = 1.0f * b.scale;
            dline.dashed = true;
            if (!push_prim(&b, &dline)) goto done;
            dlabel.type = TINTA_MERMAID_PRIM_TEXT;
            dlabel.style = frame_lb_style;
            dlabel.fill = TINTA_MERMAID_ROLE_MUTED;
            dlabel.align_h = -1;
            dlabel.x1 = left + 8.0f * b.scale;
            dlabel.y1 = div->y + 2.0f * b.scale;
            dlabel.x2 = right;
            dlabel.y2 = div->y + 2.0f * b.scale +
                        measure_text(&b, div->label, &frame_lb_style, 0.0f).h;
            if (!prim_set_text(&dlabel, div->label) || !push_prim(&b, &dlabel)) goto done;
        }
    }
    for (i = 0; i < count; i++) {
        SeqParticipant *p = TINTA_VEC_PTR(SeqParticipant, parts, i);
        TintaMermaidPrim box = prim_zero();
        TintaMermaidPrim text = prim_zero();
        box.type = TINTA_MERMAID_PRIM_ROUNDRECT;
        box.radius = 6.0f * b.scale;
        box.x1 = p->center - p->header.w * 0.5f;
        box.x2 = p->center + p->header.w * 0.5f;
        box.y1 = lifeline_bottom;
        box.y2 = lifeline_bottom + header_h;
        box.fill = TINTA_MERMAID_ROLE_FILL;
        box.stroke = TINTA_MERMAID_ROLE_STROKE;
        box.stroke_width = 1.5f * b.scale;
        if (!push_prim(&b, &box)) goto done;
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = header_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.x1 = box.x1; text.y1 = box.y1; text.x2 = box.x2; text.y2 = box.y2;
        if (!prim_set_text(&text, p->label) || !push_prim(&b, &text)) goto done;
    }
    built = builder_finish(&b, diagram_width, lifeline_bottom + header_h + 6.0f * b.scale);
    free(title);
    free(gaps);
    free(act_depth);
    seq_parts_destroy(&parts);
    seq_events_destroy(&events);
    seq_frames_destroy(&frame_stack);
    seq_frames_destroy(&closed_frames);
    tinta_vec_destroy(&open_acts);
    tinta_vec_destroy(&closed_acts);
    tinta_map_destroy(&part_ids);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free(gaps);
    free(act_depth);
    seq_parts_destroy(&parts);
    seq_events_destroy(&events);
    seq_frames_destroy(&frame_stack);
    seq_frames_destroy(&closed_frames);
    tinta_vec_destroy(&open_acts);
    tinta_vec_destroy(&closed_acts);
    tinta_map_destroy(&part_ids);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

static void decor_clear(ExtDecor *d) {
    free(d->label_from);
    free(d->label_to);
    free(d->label);
    memset(d, 0, sizeof(*d));
}

static void decors_destroy(TintaVec *decors) {
    size_t i;
    for (i = 0; i < decors->len; i++) decor_clear(TINTA_VEC_PTR(ExtDecor, *decors, i));
    tinta_vec_destroy(decors);
}

static bool graph_layout_and_edges(ExtBuilder *b, ExtGraph *g, const ExtSize *sizes,
                                   const ExtDecor *decors, float node_gap, float rank_gap,
                                   ExtRect **rects_out, size_t **ranks_out,
                                   float *max_right, float *max_bottom) {
    ExtEdge *ranking;
    bool *reversed;
    ExtRect *rects;
    size_t *ranks;
    ExtRouted *routed;
    size_t n = g->nodes.len;
    ranking = (ExtEdge *)malloc((g->edges.len ? g->edges.len : 1) * sizeof(ExtEdge));
    reversed = (bool *)calloc(g->edges.len ? g->edges.len : 1, sizeof(bool));
    rects = (ExtRect *)calloc(n ? n : 1, sizeof(ExtRect));
    ranks = (size_t *)calloc(n ? n : 1, sizeof(size_t));
    routed = (ExtRouted *)calloc(g->edges.len ? g->edges.len : 1, sizeof(ExtRouted));
    if (!ranking || !reversed || !rects || !ranks || !routed) {
        free(ranking); free(reversed); free(rects); free(ranks); free(routed);
        builder_fail(b, "Out of memory");
        return false;
    }
    acyclic_edges(g, ranking, reversed);
    if (!layout_graph(g, ranking, sizes, node_gap, rank_gap, rects, ranks,
                      max_right, max_bottom)) {
        free(ranking); free(reversed); free(rects); free(ranks); free(routed);
        builder_fail(b, "Layout failed");
        return false;
    }
    route_edges(g, rects, ranks, b->scale, routed, max_right, max_bottom);
    if (!emit_edges(b, g, routed, decors)) {
        free(ranking); free(reversed); free(rects); free(ranks); free(routed);
        return false;
    }
    free(ranking);
    free(reversed);
    free(routed);
    *rects_out = rects;
    *ranks_out = ranks;
    return true;
}

/* -------------------------------------------------------------------------- */
/* State                                                                      */
/* -------------------------------------------------------------------------- */

typedef enum StateKind { ST_NORMAL, ST_START, ST_END, ST_CHOICE, ST_FORK } StateKind;

typedef struct StateNote {
    size_t node;
    bool right_of;
    char *text;
} StateNote;

static TintaMermaidBuilt build_state(const char *source, size_t length,
                                     TintaMermaidMeasureFn measure, void *ctx,
                                     float scale) {
    ExtBuilder b;
    TintaVec lines, kinds, descs, decors, notes;
    ExtGraph g;
    bool saw_header = false;
    size_t start_node = SIZE_MAX, end_node = SIZE_MAX;
    size_t i;
    TintaMermaidTextStyle name_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle desc_style = style_make(0.9f, false, false, false);
    ExtSize *sizes = NULL;
    TintaMermaidExtSize *name_sizes = NULL;
    ExtRect *rects = NULL;
    size_t *ranks = NULL;
    float max_right = 0.0f, max_bottom = 0.0f;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    graph_init(&g);
    tinta_vec_init(&kinds, sizeof(StateKind));
    tinta_vec_init(&descs, sizeof(TintaVec));
    tinta_vec_init(&decors, sizeof(ExtDecor));
    tinta_vec_init(&notes, sizeof(StateNote));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "stateDiagram-v2", NULL) &&
                !starts_with_word(line, "stateDiagram", NULL)) {
                builder_fail(&b, "Expected stateDiagram header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "direction", &rest)) {
            set_dir(&g, rest);
            continue;
        }
        if (find_char(line, '{', 0) != SIZE_MAX || view_eq_text(line, "--") ||
            view_eq_text(line, "}")) {
            builder_fail(&b, "Composite states are not supported");
            goto done;
        }
        if (starts_with_word(line, "note", &rest)) {
            StateNote note;
            View spec = rest;
            size_t colon;
            memset(&note, 0, sizeof(note));
            if (starts_with_word(spec, "right", &spec)) note.right_of = true;
            else if (starts_with_word(spec, "left", &spec)) note.right_of = false;
            else {
                builder_fail(&b, "Unsupported note position");
                goto done;
            }
            starts_with_word(spec, "of", &spec);
            colon = find_char(spec, ':', 0);
            if (colon == SIZE_MAX) {
                builder_fail(&b, "Multi-line notes are not supported");
                goto done;
            }
            if (!graph_ensure(&g, trim_view(view_substr(spec, 0, colon)),
                              view_make("", 0), &note.node)) {
                builder_fail(&b, "Too many diagram items");
                goto done;
            }
            note.text = clean_label(trim_view(view_after(spec, colon + 1)));
            if (!note.text || !tinta_vec_push(&notes, &note)) {
                free(note.text);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        if (starts_with_word(line, "state", &rest)) {
            size_t idx;
            if (rest.len && rest.data[0] == '"') {
                size_t close = find_char(rest, '"', 1);
                View desc, after, id;
                if (close == SIZE_MAX) {
                    builder_fail(&b, "Unterminated state description");
                    goto done;
                }
                desc = view_substr(rest, 1, close - 1);
                after = trim_view(view_after(rest, close + 1));
                if (starts_with_word(after, "as", &id)) {
                    if (!graph_ensure(&g, trim_view(id), desc, &idx)) {
                        builder_fail(&b, "Too many diagram items");
                        goto done;
                    }
                } else if (!graph_ensure(&g, desc, desc, &idx)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
            } else {
                size_t marker = find_text(rest, "<<", 0);
                if (marker != SIZE_MAX) {
                    View id = trim_view(view_substr(rest, 0, marker));
                    View kind = view_after(rest, marker + 2);
                    size_t close = find_text(kind, ">>", 0);
                    StateKind sk = ST_NORMAL;
                    if (close != SIZE_MAX) kind = view_substr(kind, 0, close);
                    if (!graph_ensure(&g, id, view_make("", 0), &idx)) {
                        builder_fail(&b, "Too many diagram items");
                        goto done;
                    }
                    if (view_eq_text(kind, "choice")) sk = ST_CHOICE;
                    else if (view_eq_text(kind, "fork") || view_eq_text(kind, "join")) {
                        sk = ST_FORK;
                        free(TINTA_VEC_AT(char *, g.nodes, idx));
                        TINTA_VEC_AT(char *, g.nodes, idx) = dup_cstr("");
                    }
                    while (kinds.len < g.nodes.len) {
                        StateKind nrm = ST_NORMAL;
                        TintaVec empty;
                        tinta_vec_init(&empty, sizeof(char *));
                        tinta_vec_push(&kinds, &nrm);
                        tinta_vec_push(&descs, &empty);
                    }
                    TINTA_VEC_AT(StateKind, kinds, idx) = sk;
                } else if (!graph_ensure(&g, trim_view(rest), view_make("", 0), &idx)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
            }
            while (kinds.len < g.nodes.len) {
                StateKind nrm = ST_NORMAL;
                TintaVec empty;
                tinta_vec_init(&empty, sizeof(char *));
                tinta_vec_push(&kinds, &nrm);
                tinta_vec_push(&descs, &empty);
            }
            continue;
        }
        {
            size_t arrow = find_text(line, "-->", 0);
            if (arrow != SIZE_MAX) {
                View from_id = trim_view(view_substr(line, 0, arrow));
                View after = view_after(line, arrow + 3);
                View to_id;
                char *label = NULL;
                size_t colon = find_char(after, ':', 0);
                size_t from, to;
                ExtDecor decor;
                if (colon != SIZE_MAX) {
                    to_id = trim_view(view_substr(after, 0, colon));
                    label = clean_label(trim_view(view_after(after, colon + 1)));
                } else {
                    to_id = trim_view(after);
                    label = dup_cstr("");
                }
                if (!from_id.len || !to_id.len) {
                    free(label);
                    builder_fail(&b, "Transition needs two states");
                    goto done;
                }
                if (view_eq_text(from_id, "[*]")) {
                    if (start_node == SIZE_MAX) {
                        if (!graph_ensure(&g, view_text("__start"), view_text(" "),
                                          &start_node)) {
                            free(label);
                            builder_fail(&b, "Too many diagram items");
                            goto done;
                        }
                    }
                    from = start_node;
                } else if (!graph_ensure(&g, from_id, view_make("", 0), &from)) {
                    free(label);
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                if (view_eq_text(to_id, "[*]")) {
                    if (end_node == SIZE_MAX) {
                        if (!graph_ensure(&g, view_text("__end"), view_text(" "),
                                          &end_node)) {
                            free(label);
                            builder_fail(&b, "Too many diagram items");
                            goto done;
                        }
                    }
                    to = end_node;
                } else if (!graph_ensure(&g, to_id, view_make("", 0), &to)) {
                    free(label);
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                if (!graph_add_edge(&g, from, to, label ? label : "")) {
                    free(label);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                free(label);
                memset(&decor, 0, sizeof(decor));
                decor.at_to = EXT_MARK_FILLED_ARROW;
                tinta_vec_push(&decors, &decor);
                while (kinds.len < g.nodes.len) {
                    StateKind nrm = ST_NORMAL;
                    TintaVec empty;
                    tinta_vec_init(&empty, sizeof(char *));
                    tinta_vec_push(&kinds, &nrm);
                    tinta_vec_push(&descs, &empty);
                }
                if (start_node != SIZE_MAX)
                    TINTA_VEC_AT(StateKind, kinds, start_node) = ST_START;
                if (end_node != SIZE_MAX)
                    TINTA_VEC_AT(StateKind, kinds, end_node) = ST_END;
                continue;
            }
        }
        {
            size_t colon = find_char(line, ':', 0);
            if (colon != SIZE_MAX && colon > 0) {
                size_t node;
                char *desc;
                if (!graph_ensure(&g, trim_view(view_substr(line, 0, colon)),
                                  view_make("", 0), &node)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                while (kinds.len < g.nodes.len) {
                    StateKind nrm = ST_NORMAL;
                    TintaVec empty;
                    tinta_vec_init(&empty, sizeof(char *));
                    tinta_vec_push(&kinds, &nrm);
                    tinta_vec_push(&descs, &empty);
                }
                desc = clean_label(trim_view(view_after(line, colon + 1)));
                if (!desc || !tinta_vec_push(&TINTA_VEC_AT(TintaVec, descs, node), &desc)) {
                    free(desc);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                continue;
            }
        }
        builder_fail(&b, "Unsupported state statement");
        goto done;
    }
    if (!g.nodes.len) {
        builder_fail(&b, "No states");
        goto done;
    }
    while (kinds.len < g.nodes.len) {
        StateKind nrm = ST_NORMAL;
        TintaVec empty;
        tinta_vec_init(&empty, sizeof(char *));
        tinta_vec_push(&kinds, &nrm);
        tinta_vec_push(&descs, &empty);
    }
    if (start_node != SIZE_MAX) {
        TINTA_VEC_AT(StateKind, kinds, start_node) = ST_START;
        free(TINTA_VEC_AT(char *, g.nodes, start_node));
        TINTA_VEC_AT(char *, g.nodes, start_node) = dup_cstr("");
    }
    if (end_node != SIZE_MAX) {
        TINTA_VEC_AT(StateKind, kinds, end_node) = ST_END;
        free(TINTA_VEC_AT(char *, g.nodes, end_node));
        TINTA_VEC_AT(char *, g.nodes, end_node) = dup_cstr("");
    }
    sizes = (ExtSize *)calloc(g.nodes.len, sizeof(ExtSize));
    name_sizes = (TintaMermaidExtSize *)calloc(g.nodes.len, sizeof(TintaMermaidExtSize));
    if (!sizes || !name_sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    {
        bool vertical = g.direction == EXT_DIR_TB || g.direction == EXT_DIR_BT;
        for (i = 0; i < g.nodes.len; i++) {
            StateKind kind = TINTA_VEC_AT(StateKind, kinds, i);
            if (kind == ST_START || kind == ST_END) {
                sizes[i].w = sizes[i].h = 16.0f * b.scale;
            } else if (kind == ST_CHOICE) {
                sizes[i].w = sizes[i].h = 36.0f * b.scale;
            } else if (kind == ST_FORK) {
                sizes[i].w = vertical ? 72.0f * b.scale : 9.0f * b.scale;
                sizes[i].h = vertical ? 9.0f * b.scale : 72.0f * b.scale;
            } else {
                TintaMermaidExtSize name =
                    measure_text(&b, TINTA_VEC_AT(char *, g.nodes, i), &name_style, 0.0f);
                TintaVec *list = TINTA_VEC_PTR(TintaVec, descs, i);
                float width = name.w, height = name.h;
                size_t d;
                name_sizes[i] = name;
                for (d = 0; d < list->len; d++) {
                    TintaMermaidExtSize sz =
                        measure_text(&b, TINTA_VEC_AT(char *, *list, d), &desc_style, 0.0f);
                    width = maxf(width, sz.w);
                    height += sz.h;
                }
                if (list->len) height += 6.0f * b.scale;
                sizes[i].w = maxf(56.0f * b.scale, width + 24.0f * b.scale);
                sizes[i].h = height + 16.0f * b.scale;
            }
        }
    }
    if (!graph_layout_and_edges(&b, &g, sizes, (ExtDecor *)decors.data, 34.0f * b.scale,
                                64.0f * b.scale, &rects, &ranks, &max_right, &max_bottom))
        goto done;
    for (i = 0; i < g.nodes.len; i++) {
        const ExtRect *rect = &rects[i];
        StateKind kind = TINTA_VEC_AT(StateKind, kinds, i);
        if (kind == ST_START) {
            TintaMermaidPrim dot = prim_zero();
            dot.type = TINTA_MERMAID_PRIM_ELLIPSE;
            dot.x1 = rect->left; dot.y1 = rect->top; dot.x2 = rect->right; dot.y2 = rect->bottom;
            dot.fill = TINTA_MERMAID_ROLE_ACCENT;
            if (!push_prim(&b, &dot)) goto done;
        } else if (kind == ST_END) {
            TintaMermaidPrim ring = prim_zero();
            TintaMermaidPrim dot = prim_zero();
            float inset = 4.0f * b.scale;
            ring.type = TINTA_MERMAID_PRIM_ELLIPSE;
            ring.x1 = rect->left; ring.y1 = rect->top; ring.x2 = rect->right;
            ring.y2 = rect->bottom;
            ring.stroke = TINTA_MERMAID_ROLE_ACCENT;
            ring.stroke_width = 1.6f * b.scale;
            if (!push_prim(&b, &ring)) goto done;
            dot.type = TINTA_MERMAID_PRIM_ELLIPSE;
            dot.x1 = rect->left + inset; dot.y1 = rect->top + inset;
            dot.x2 = rect->right - inset; dot.y2 = rect->bottom - inset;
            dot.fill = TINTA_MERMAID_ROLE_ACCENT;
            if (!push_prim(&b, &dot)) goto done;
        } else if (kind == ST_CHOICE) {
            float cx = (rect->left + rect->right) * 0.5f;
            float cy = (rect->top + rect->bottom) * 0.5f;
            TintaMermaidExtPoint pts[4] = {
                {cx, rect->top}, {rect->right, cy}, {cx, rect->bottom}, {rect->left, cy}};
            if (!emit_poly(&b, pts, 4, TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE,
                           b.scale))
                goto done;
        } else if (kind == ST_FORK) {
            TintaMermaidPrim bar = prim_zero();
            bar.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            bar.radius = 3.0f * b.scale;
            bar.x1 = rect->left; bar.y1 = rect->top; bar.x2 = rect->right; bar.y2 = rect->bottom;
            bar.fill = TINTA_MERMAID_ROLE_ACCENT;
            if (!push_prim(&b, &bar)) goto done;
        } else {
            TintaMermaidPrim box = prim_zero();
            TintaVec *list = TINTA_VEC_PTR(TintaVec, descs, i);
            box.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            box.radius = 7.0f * b.scale;
            box.x1 = rect->left; box.y1 = rect->top; box.x2 = rect->right; box.y2 = rect->bottom;
            box.fill = TINTA_MERMAID_ROLE_FILL;
            box.stroke = TINTA_MERMAID_ROLE_STROKE;
            box.stroke_width = 1.5f * b.scale;
            if (!push_prim(&b, &box)) goto done;
            if (!list->len) {
                TintaMermaidPrim name = prim_zero();
                name.type = TINTA_MERMAID_PRIM_TEXT;
                name.style = name_style;
                name.fill = TINTA_MERMAID_ROLE_TEXT;
                name.x1 = rect->left; name.y1 = rect->top; name.x2 = rect->right;
                name.y2 = rect->bottom;
                if (!prim_set_text(&name, TINTA_VEC_AT(char *, g.nodes, i)) ||
                    !push_prim(&b, &name))
                    goto done;
            } else {
                float name_h = name_sizes[i].h + 8.0f * b.scale;
                TintaMermaidPrim name = prim_zero();
                TintaMermaidPrim sep = prim_zero();
                TintaMermaidPrim body = prim_zero();
                char *joined;
                const char **parts = (const char **)list->data;
                name.type = TINTA_MERMAID_PRIM_TEXT;
                name.style = name_style;
                name.fill = TINTA_MERMAID_ROLE_TEXT;
                name.x1 = rect->left; name.y1 = rect->top; name.x2 = rect->right;
                name.y2 = rect->top + name_h;
                if (!prim_set_text(&name, TINTA_VEC_AT(char *, g.nodes, i)) ||
                    !push_prim(&b, &name))
                    goto done;
                sep.type = TINTA_MERMAID_PRIM_LINE;
                sep.x1 = rect->left; sep.y1 = rect->top + name_h;
                sep.x2 = rect->right; sep.y2 = sep.y1;
                sep.stroke = TINTA_MERMAID_ROLE_STROKE;
                sep.stroke_width = 1.0f * b.scale;
                if (!push_prim(&b, &sep)) goto done;
                joined = join_strings(parts, list->len, "\n");
                body.type = TINTA_MERMAID_PRIM_TEXT;
                body.style = desc_style;
                body.fill = TINTA_MERMAID_ROLE_TEXT;
                body.align_h = -1;
                body.x1 = rect->left + 10.0f * b.scale;
                body.y1 = rect->top + name_h + 3.0f * b.scale;
                body.x2 = rect->right - 10.0f * b.scale;
                body.y2 = rect->bottom - 3.0f * b.scale;
                if (!joined || !prim_set_text(&body, joined) || !push_prim(&b, &body)) {
                    free(joined);
                    goto done;
                }
                free(joined);
            }
        }
    }
    {
        TintaMermaidTextStyle note_style = style_make(0.9f, false, false, false);
        for (i = 0; i < notes.len; i++) {
            StateNote *note = TINTA_VEC_PTR(StateNote, notes, i);
            const ExtRect *rect = &rects[note->node];
            TintaMermaidExtSize size = measure_text(&b, note->text, &note_style, 220.0f * b.scale);
            float width = size.w + 16.0f * b.scale;
            float height = size.h + 10.0f * b.scale;
            float top = (rect->top + rect->bottom) * 0.5f - height * 0.5f;
            float left = note->right_of ? rect->right + 16.0f * b.scale
                                        : rect->left - 16.0f * b.scale - width;
            TintaMermaidPrim box = prim_zero();
            TintaMermaidPrim text = prim_zero();
            TintaMermaidPrim conn = prim_zero();
            box.type = TINTA_MERMAID_PRIM_RECT;
            box.x1 = left; box.y1 = top; box.x2 = left + width; box.y2 = top + height;
            box.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
            box.stroke = TINTA_MERMAID_ROLE_STROKE;
            box.stroke_width = 1.0f * b.scale;
            if (!push_prim(&b, &box)) goto done;
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = note_style;
            text.fill = TINTA_MERMAID_ROLE_TEXT;
            text.x1 = left + 8.0f * b.scale; text.y1 = top + 5.0f * b.scale;
            text.x2 = left + width - 8.0f * b.scale; text.y2 = top + height - 5.0f * b.scale;
            if (!prim_set_text(&text, note->text) || !push_prim(&b, &text)) goto done;
            conn.type = TINTA_MERMAID_PRIM_LINE;
            conn.x1 = note->right_of ? rect->right : rect->left;
            conn.y1 = (rect->top + rect->bottom) * 0.5f;
            conn.x2 = note->right_of ? left : left + width;
            conn.y2 = top + height * 0.5f;
            conn.stroke = TINTA_MERMAID_ROLE_MUTED;
            conn.stroke_width = 1.0f * b.scale;
            conn.dashed = true;
            if (!push_prim(&b, &conn)) goto done;
            max_right = maxf(max_right, left + width);
            max_bottom = maxf(max_bottom, top + height);
        }
    }
    built = builder_finish(&b, max_right + 8.0f * b.scale, max_bottom + 8.0f * b.scale);
    normalize_left(&built);
    free(sizes); free(name_sizes); free(rects); free(ranks);
    for (i = 0; i < descs.len; i++) free_string_vec(TINTA_VEC_PTR(TintaVec, descs, i));
    tinta_vec_destroy(&descs);
    tinta_vec_destroy(&kinds);
    decors_destroy(&decors);
    for (i = 0; i < notes.len; i++) free(TINTA_VEC_AT(StateNote, notes, i).text);
    tinta_vec_destroy(&notes);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(sizes); free(name_sizes); free(rects); free(ranks);
    for (i = 0; i < descs.len; i++) free_string_vec(TINTA_VEC_PTR(TintaVec, descs, i));
    tinta_vec_destroy(&descs);
    tinta_vec_destroy(&kinds);
    decors_destroy(&decors);
    for (i = 0; i < notes.len; i++) free(TINTA_VEC_AT(StateNote, notes, i).text);
    tinta_vec_destroy(&notes);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct ClassMembers {
    char *stereotype;
    TintaVec attributes;
    TintaVec methods;
} ClassMembers;

typedef struct ClassNote {
    char *text;
    size_t target;
} ClassNote;

typedef struct MeasuredClass {
    TintaMermaidExtSize name;
    TintaMermaidExtSize stereotype;
    float attr_h;
    float method_h;
} MeasuredClass;

static void members_init(ClassMembers *m) {
    memset(m, 0, sizeof(*m));
    tinta_vec_init(&m->attributes, sizeof(char *));
    tinta_vec_init(&m->methods, sizeof(char *));
}

static void members_destroy_at(ClassMembers *m) {
    free(m->stereotype);
    free_string_vec(&m->attributes);
    free_string_vec(&m->methods);
}

static char *display_generics(const char *value) {
    char *out = dup_cstr(value);
    size_t i;
    bool open = true;
    if (!out) return NULL;
    for (i = 0; out[i]; i++) {
        if (out[i] == '~') {
            out[i] = open ? '<' : '>';
            open = !open;
        }
    }
    return out;
}

static bool add_class_member(ClassMembers *m, View raw) {
    View trimmed = trim_view(raw);
    char *display;
    if (!trimmed.len) return true;
    if (trimmed.len >= 4 && trimmed.data[0] == '<' && trimmed.data[1] == '<') {
        size_t close = find_text(trimmed, ">>", 0);
        if (close != SIZE_MAX) {
            TintaStr8 s;
            View inner = trim_view(view_substr(trimmed, 2, close - 2));
            if (!tinta_str8_init(&s) || !tinta_str8_append(&s, "<<", 2) ||
                !tinta_str8_append(&s, inner.data, inner.len) ||
                !tinta_str8_append(&s, ">>", 2)) {
                tinta_str8_destroy(&s);
                return false;
            }
            free(m->stereotype);
            m->stereotype = s.data;
            return true;
        }
    }
    {
        char *cleaned = clean_label(trimmed);
        display = display_generics(cleaned);
        free(cleaned);
    }
    if (!display) return false;
    if (strchr(display, '(')) {
        if (!tinta_vec_push(&m->methods, &display)) {
            free(display);
            return false;
        }
    } else if (!tinta_vec_push(&m->attributes, &display)) {
        free(display);
        return false;
    }
    return true;
}

static View strip_css(View id) {
    size_t css = find_text(id, ":::", 0);
    return css == SIZE_MAX ? id : trim_view(view_substr(id, 0, css));
}

static bool class_ensure(ExtGraph *g, View id, size_t *index) {
    char *tmp = dup_view(strip_css(id));
    char *display;
    bool ok;
    if (!tmp) return false;
    display = display_generics(tmp);
    free(tmp);
    if (!display) return false;
    ok = graph_ensure(g, view_text(display), view_text(display), index);
    free(display);
    return ok;
}

static void grow_members(TintaVec *members, size_t n) {
    while (members->len < n) {
        ClassMembers empty;
        members_init(&empty);
        tinta_vec_push(members, &empty);
    }
}

static TintaMermaidBuilt build_class(const char *source, size_t length,
                                     TintaMermaidMeasureFn measure, void *ctx,
                                     float scale) {
    ExtBuilder b;
    TintaVec lines, members, decors, notes;
    ExtGraph g;
    bool saw_header = false;
    size_t open_block = SIZE_MAX;
    size_t i;
    TintaMermaidTextStyle name_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle stereo_style = style_make(0.85f, false, true, false);
    TintaMermaidTextStyle member_style = style_make(0.9f, false, false, false);
    MeasuredClass *measured = NULL;
    ExtSize *sizes = NULL;
    ExtRect *rects = NULL;
    size_t *ranks = NULL;
    float max_right = 0.0f, max_bottom = 0.0f;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    graph_init(&g);
    tinta_vec_init(&members, sizeof(ClassMembers));
    tinta_vec_init(&decors, sizeof(ExtDecor));
    tinta_vec_init(&notes, sizeof(ClassNote));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "classDiagram", NULL) &&
                !starts_with_word(line, "classDiagram-v2", NULL)) {
                builder_fail(&b, "Expected classDiagram header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (open_block != SIZE_MAX) {
            if (view_eq_text(line, "}")) open_block = SIZE_MAX;
            else if (!add_class_member(TINTA_VEC_PTR(ClassMembers, members, open_block), line)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        if (starts_with_word(line, "direction", &rest)) {
            set_dir(&g, rest);
            continue;
        }
        if (starts_with_word(line, "click", &rest) || starts_with_word(line, "callback", &rest) ||
            starts_with_word(line, "link", &rest) || starts_with_word(line, "style", &rest) ||
            starts_with_word(line, "classDef", &rest) ||
            starts_with_word(line, "cssClass", &rest))
            continue;
        if (starts_with_word(line, "note", &rest)) {
            ClassNote note;
            View spec = rest, target;
            memset(&note, 0, sizeof(note));
            note.target = SIZE_MAX;
            if (starts_with_word(spec, "for", &target)) {
                size_t quote = find_char(target, '"', 0);
                if (quote == SIZE_MAX) {
                    builder_fail(&b, "Bad class note");
                    goto done;
                }
                if (!class_ensure(&g, trim_view(view_substr(target, 0, quote)), &note.target)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                spec = view_after(target, quote);
            }
            if (!take_leading_quoted(&spec, &note.text)) {
                builder_fail(&b, "Bad class note");
                goto done;
            }
            {
                char *cleaned = clean_label(view_text(note.text));
                free(note.text);
                note.text = cleaned;
            }
            if (!note.text || !tinta_vec_push(&notes, &note)) {
                free(note.text);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        if (starts_with_word(line, "namespace", &rest)) {
            builder_fail(&b, "Namespaces are not supported");
            goto done;
        }
        if (line.len >= 2 && line.data[0] == '<' && line.data[1] == '<') {
            size_t close = find_text(line, ">>", 0);
            if (close != SIZE_MAX) {
                View name = trim_view(view_after(line, close + 2));
                if (name.len) {
                    size_t node;
                    TintaStr8 s;
                    View inner;
                    if (!class_ensure(&g, name, &node)) {
                        builder_fail(&b, "Too many diagram items");
                        goto done;
                    }
                    grow_members(&members, g.nodes.len);
                    inner = trim_view(view_substr(line, 2, close - 2));
                    if (!tinta_str8_init(&s) || !tinta_str8_append(&s, "<<", 2) ||
                        !tinta_str8_append(&s, inner.data, inner.len) ||
                        !tinta_str8_append(&s, ">>", 2)) {
                        tinta_str8_destroy(&s);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                    free(TINTA_VEC_AT(ClassMembers, members, node).stereotype);
                    TINTA_VEC_AT(ClassMembers, members, node).stereotype = s.data;
                    continue;
                }
            }
            builder_fail(&b, "Unsupported annotation");
            goto done;
        }
        if (starts_with_word(line, "class", &rest)) {
            View spec = rest;
            bool opens = false;
            size_t node;
            if (spec.len && spec.data[spec.len - 1] == '{') {
                opens = true;
                spec = trim_view(view_substr(spec, 0, spec.len - 1));
            }
            if (!class_ensure(&g, spec, &node)) {
                builder_fail(&b, "Too many diagram items");
                goto done;
            }
            grow_members(&members, g.nodes.len);
            if (opens) open_block = node;
            continue;
        }
        {
            size_t line_pos = SIZE_MAX;
            bool dashed = false;
            size_t k;
            for (k = 0; k + 1 < line.len; k++) {
                if (line.data[k] == '-' && line.data[k + 1] == '-') {
                    line_pos = k;
                    break;
                }
                if (line.data[k] == '.' && line.data[k + 1] == '.') {
                    line_pos = k;
                    dashed = true;
                    break;
                }
            }
            if (line_pos != SIZE_MAX) {
                View left_part = view_substr(line, 0, line_pos);
                View right_part = view_after(line, line_pos + 2);
                ExtMarker left_m = EXT_MARK_NONE, right_m = EXT_MARK_NONE;
                size_t left_len = 0, right_len = 0;
                char *label = NULL, *left_mult, *right_mult = NULL;
                View left_id, right_id;
                size_t from, to, colon;
                ExtDecor decor;
                if (left_part.len >= 2 && left_part.data[left_part.len - 2] == '<' &&
                    left_part.data[left_part.len - 1] == '|') {
                    left_m = EXT_MARK_HOLLOW_TRI;
                    left_len = 2;
                } else if (left_part.len) {
                    char last = left_part.data[left_part.len - 1];
                    if (last == '*') {
                        left_m = EXT_MARK_FILLED_DIAMOND;
                        left_len = 1;
                    } else if (last == 'o') {
                        left_m = EXT_MARK_HOLLOW_DIAMOND;
                        left_len = 1;
                    } else if (last == '<') {
                        left_m = EXT_MARK_OPEN_ARROW;
                        left_len = 1;
                    }
                }
                left_part = view_substr(left_part, 0, left_part.len - left_len);
                if (right_part.len >= 2 && right_part.data[0] == '|' &&
                    right_part.data[1] == '>') {
                    right_m = EXT_MARK_HOLLOW_TRI;
                    right_len = 2;
                } else if (right_part.len) {
                    char first = right_part.data[0];
                    if (first == '*') {
                        right_m = EXT_MARK_FILLED_DIAMOND;
                        right_len = 1;
                    } else if (first == 'o') {
                        right_m = EXT_MARK_HOLLOW_DIAMOND;
                        right_len = 1;
                    } else if (first == '>') {
                        right_m = EXT_MARK_OPEN_ARROW;
                        right_len = 1;
                    }
                }
                right_part = view_after(right_part, right_len);
                colon = find_char(right_part, ':', 0);
                if (colon != SIZE_MAX) {
                    label = clean_label(trim_view(view_after(right_part, colon + 1)));
                    right_part = view_substr(right_part, 0, colon);
                }
                left_mult = take_trailing_quoted(&left_part);
                take_leading_quoted(&right_part, &right_mult);
                left_id = trim_view(left_part);
                right_id = trim_view(right_part);
                if (!left_id.len || !right_id.len) {
                    free(label);
                    free(left_mult);
                    free(right_mult);
                    builder_fail(&b, "Relation needs two classes");
                    goto done;
                }
                if (!class_ensure(&g, left_id, &from) || !class_ensure(&g, right_id, &to)) {
                    free(label);
                    free(left_mult);
                    free(right_mult);
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                grow_members(&members, g.nodes.len);
                if (!graph_add_edge(&g, from, to, label ? label : "")) {
                    free(label);
                    free(left_mult);
                    free(right_mult);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                free(label);
                memset(&decor, 0, sizeof(decor));
                decor.at_from = left_m;
                decor.at_to = right_m;
                decor.dashed = dashed;
                decor.label_from = left_mult;
                decor.label_to = right_mult;
                tinta_vec_push(&decors, &decor);
                continue;
            }
        }
        {
            size_t colon = find_char(line, ':', 0);
            if (colon != SIZE_MAX && colon > 0) {
                size_t node;
                if (!class_ensure(&g, trim_view(view_substr(line, 0, colon)), &node)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                grow_members(&members, g.nodes.len);
                if (!add_class_member(TINTA_VEC_PTR(ClassMembers, members, node),
                                      view_after(line, colon + 1))) {
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                continue;
            }
        }
        builder_fail(&b, "Unsupported class statement");
        goto done;
    }
    if (!g.nodes.len) {
        builder_fail(&b, "No classes");
        goto done;
    }
    grow_members(&members, g.nodes.len);
    measured = (MeasuredClass *)calloc(g.nodes.len, sizeof(MeasuredClass));
    sizes = (ExtSize *)calloc(g.nodes.len, sizeof(ExtSize));
    if (!measured || !sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < g.nodes.len; i++) {
        ClassMembers *cm = TINTA_VEC_PTR(ClassMembers, members, i);
        MeasuredClass *node = &measured[i];
        float width, height;
        size_t m;
        node->name = measure_text(&b, TINTA_VEC_AT(char *, g.nodes, i), &name_style, 0.0f);
        width = node->name.w;
        height = node->name.h + 12.0f * b.scale;
        if (cm->stereotype && cm->stereotype[0]) {
            node->stereotype = measure_text(&b, cm->stereotype, &stereo_style, 0.0f);
            width = maxf(width, node->stereotype.w);
            height += node->stereotype.h;
        }
        for (m = 0; m < cm->attributes.len; m++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(char *, cm->attributes, m), &member_style, 0.0f);
            width = maxf(width, sz.w);
            node->attr_h += sz.h + 3.0f * b.scale;
        }
        for (m = 0; m < cm->methods.len; m++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(char *, cm->methods, m), &member_style, 0.0f);
            width = maxf(width, sz.w);
            node->method_h += sz.h + 3.0f * b.scale;
        }
        if (cm->attributes.len || cm->methods.len)
            height += node->attr_h + node->method_h + 16.0f * b.scale;
        sizes[i].w = maxf(74.0f * b.scale, width + 24.0f * b.scale);
        sizes[i].h = height;
    }
    if (!graph_layout_and_edges(&b, &g, sizes, (ExtDecor *)decors.data, 34.0f * b.scale,
                                76.0f * b.scale, &rects, &ranks, &max_right, &max_bottom))
        goto done;
    for (i = 0; i < g.nodes.len; i++) {
        const ExtRect *rect = &rects[i];
        ClassMembers *cm = TINTA_VEC_PTR(ClassMembers, members, i);
        MeasuredClass *node = &measured[i];
        TintaMermaidPrim box = prim_zero();
        TintaMermaidPrim name = prim_zero();
        float y = rect->top + 6.0f * b.scale;
        int pass;
        box.type = TINTA_MERMAID_PRIM_ROUNDRECT;
        box.radius = 4.0f * b.scale;
        box.x1 = rect->left;
        box.y1 = rect->top;
        box.x2 = rect->right;
        box.y2 = rect->bottom;
        box.fill = TINTA_MERMAID_ROLE_FILL;
        box.stroke = TINTA_MERMAID_ROLE_STROKE;
        box.stroke_width = 1.5f * b.scale;
        if (!push_prim(&b, &box)) goto done;
        if (cm->stereotype && cm->stereotype[0]) {
            TintaMermaidPrim stereo = prim_zero();
            stereo.type = TINTA_MERMAID_PRIM_TEXT;
            stereo.style = stereo_style;
            stereo.fill = TINTA_MERMAID_ROLE_MUTED;
            stereo.x1 = rect->left;
            stereo.y1 = y;
            stereo.x2 = rect->right;
            stereo.y2 = y + node->stereotype.h;
            if (!prim_set_text(&stereo, cm->stereotype) || !push_prim(&b, &stereo)) goto done;
            y += node->stereotype.h;
        }
        name.type = TINTA_MERMAID_PRIM_TEXT;
        name.style = name_style;
        name.fill = TINTA_MERMAID_ROLE_TEXT;
        name.x1 = rect->left;
        name.y1 = y;
        name.x2 = rect->right;
        name.y2 = y + node->name.h;
        if (!prim_set_text(&name, TINTA_VEC_AT(char *, g.nodes, i)) || !push_prim(&b, &name))
            goto done;
        y += node->name.h + 6.0f * b.scale;
        if (cm->attributes.len || cm->methods.len) {
            for (pass = 0; pass < 2; pass++) {
                TintaVec *entries = pass == 0 ? &cm->attributes : &cm->methods;
                float body_h = pass == 0 ? node->attr_h : node->method_h;
                TintaMermaidPrim sep = prim_zero();
                sep.type = TINTA_MERMAID_PRIM_LINE;
                sep.x1 = rect->left;
                sep.y1 = y;
                sep.x2 = rect->right;
                sep.y2 = y;
                sep.stroke = TINTA_MERMAID_ROLE_STROKE;
                sep.stroke_width = 1.0f * b.scale;
                if (!push_prim(&b, &sep)) goto done;
                y += 4.0f * b.scale;
                if (entries->len) {
                    char *joined = join_strings((const char **)entries->data, entries->len, "\n");
                    TintaMermaidPrim body = prim_zero();
                    body.type = TINTA_MERMAID_PRIM_TEXT;
                    body.style = member_style;
                    body.fill = TINTA_MERMAID_ROLE_TEXT;
                    body.align_h = -1;
                    body.align_v = -1;
                    body.x1 = rect->left + 12.0f * b.scale;
                    body.y1 = y;
                    body.x2 = rect->right - 12.0f * b.scale;
                    body.y2 = y + body_h;
                    if (!joined || !prim_set_text(&body, joined) || !push_prim(&b, &body)) {
                        free(joined);
                        goto done;
                    }
                    free(joined);
                }
                y += body_h + 4.0f * b.scale;
            }
        }
    }
    if (notes.len) {
        TintaMermaidTextStyle note_style = style_make(0.85f, false, false, false);
        float note_pad = 8.0f * b.scale;
        float note_wrap = 240.0f * b.scale;
        float float_y = max_bottom + 16.0f * b.scale;
        for (i = 0; i < notes.len; i++) {
            ClassNote *note = TINTA_VEC_PTR(ClassNote, notes, i);
            TintaMermaidExtSize size = measure_text(&b, note->text, &note_style, note_wrap);
            float width = minf(size.w, note_wrap) + note_pad * 2.0f;
            float height = size.h + note_pad * 2.0f;
            float x, top;
            TintaMermaidPrim box = prim_zero();
            TintaMermaidPrim text = prim_zero();
            if (note->target != SIZE_MAX && note->target < g.nodes.len) {
                const ExtRect *rect = &rects[note->target];
                float cx = (rect->left + rect->right) * 0.5f;
                TintaMermaidPrim link = prim_zero();
                x = cx - width * 0.5f;
                top = rect->bottom + 18.0f * b.scale;
                link.type = TINTA_MERMAID_PRIM_LINE;
                link.x1 = cx;
                link.y1 = rect->bottom;
                link.x2 = cx;
                link.y2 = top;
                link.stroke = TINTA_MERMAID_ROLE_MUTED;
                link.stroke_width = 1.2f * b.scale;
                link.dashed = true;
                if (!push_prim(&b, &link)) goto done;
            } else {
                x = 0.0f;
                top = float_y;
                float_y += height + 10.0f * b.scale;
            }
            box.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            box.radius = 4.0f * b.scale;
            box.x1 = x;
            box.y1 = top;
            box.x2 = x + width;
            box.y2 = top + height;
            box.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
            box.stroke = TINTA_MERMAID_ROLE_STROKE;
            box.stroke_width = 1.0f * b.scale;
            if (!push_prim(&b, &box)) goto done;
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = note_style;
            text.fill = TINTA_MERMAID_ROLE_TEXT;
            text.align_h = -1;
            text.align_v = -1;
            text.x1 = x + note_pad;
            text.y1 = top + note_pad;
            text.x2 = x + width - note_pad;
            text.y2 = top + height - note_pad;
            if (!prim_set_text(&text, note->text) || !push_prim(&b, &text)) goto done;
            max_right = maxf(max_right, x + width);
            max_bottom = maxf(max_bottom, top + height);
        }
    }
    built = builder_finish(&b, max_right + 8.0f * b.scale, max_bottom + 8.0f * b.scale);
    normalize_left(&built);
    free(measured);
    free(sizes);
    free(rects);
    free(ranks);
    for (i = 0; i < members.len; i++) members_destroy_at(TINTA_VEC_PTR(ClassMembers, members, i));
    tinta_vec_destroy(&members);
    decors_destroy(&decors);
    for (i = 0; i < notes.len; i++) free(TINTA_VEC_AT(ClassNote, notes, i).text);
    tinta_vec_destroy(&notes);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(measured);
    free(sizes);
    free(rects);
    free(ranks);
    for (i = 0; i < members.len; i++) members_destroy_at(TINTA_VEC_PTR(ClassMembers, members, i));
    tinta_vec_destroy(&members);
    decors_destroy(&decors);
    for (i = 0; i < notes.len; i++) free(TINTA_VEC_AT(ClassNote, notes, i).text);
    tinta_vec_destroy(&notes);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

/* -------------------------------------------------------------------------- */
/* ER                                                                         */
/* -------------------------------------------------------------------------- */

typedef struct ErAttribute {
    char *type;
    char *name;
    char *keys;
} ErAttribute;

typedef struct MeasuredEntity {
    TintaMermaidExtSize title;
    float row_h, type_w, name_w, keys_w;
} MeasuredEntity;

static bool is_card_char(char c) {
    return c == '|' || c == 'o' || c == '{' || c == '}';
}

static ExtMarker cardinality_marker(View card) {
    bool many = find_char(card, '{', 0) != SIZE_MAX || find_char(card, '}', 0) != SIZE_MAX;
    bool zero = find_char(card, 'o', 0) != SIZE_MAX;
    size_t bars = 0, i;
    for (i = 0; i < card.len; i++) {
        if (card.data[i] == '|') bars++;
    }
    if (many) {
        if (zero) return EXT_MARK_ZERO_MANY;
        if (bars > 0) return EXT_MARK_ONE_MANY;
        return EXT_MARK_CROW_MANY;
    }
    if (zero) return EXT_MARK_ZERO_ONE;
    if (bars >= 1) return EXT_MARK_ONE;
    return EXT_MARK_NONE;
}

static View entity_name(View id) {
    size_t bracket;
    id = trim_view(id);
    if (id.len >= 2 && id.data[0] == '"' && id.data[id.len - 1] == '"') {
        id = view_substr(id, 1, id.len - 2);
    }
    bracket = find_char(id, '[', 0);
    if (bracket != SIZE_MAX) id = trim_view(view_substr(id, 0, bracket));
    return id;
}

static TintaMermaidBuilt build_er(const char *source, size_t length,
                                  TintaMermaidMeasureFn measure, void *ctx,
                                  float scale) {
    ExtBuilder b;
    TintaVec lines, attrs, decors;
    ExtGraph g;
    bool saw_header = false;
    size_t open_block = SIZE_MAX;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle attr_style = style_make(0.9f, false, false, false);
    TintaMermaidTextStyle key_style = style_make(0.9f, false, true, false);
    MeasuredEntity *measured = NULL;
    ExtSize *sizes = NULL;
    ExtRect *rects = NULL;
    size_t *ranks = NULL;
    float max_right = 0.0f, max_bottom = 0.0f;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    graph_init(&g);
    tinta_vec_init(&attrs, sizeof(TintaVec));
    tinta_vec_init(&decors, sizeof(ExtDecor));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        if (!saw_header) {
            if (!starts_with_word(line, "erDiagram", NULL)) {
                builder_fail(&b, "Expected erDiagram header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (open_block != SIZE_MAX) {
            if (view_eq_text(line, "}")) {
                open_block = SIZE_MAX;
                continue;
            }
            {
                ErAttribute attr;
                char *cleaned = clean_label(line);
                View rest;
                size_t quote, space;
                memset(&attr, 0, sizeof(attr));
                if (!cleaned) {
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                rest = view_text(cleaned);
                quote = find_char(rest, '"', 0);
                if (quote != SIZE_MAX) rest = trim_view(view_substr(rest, 0, quote));
                space = find_char(rest, ' ', 0);
                if (space == SIZE_MAX) {
                    attr.name = dup_view(rest);
                    attr.type = dup_cstr("");
                    attr.keys = dup_cstr("");
                } else {
                    View rem;
                    size_t name_end;
                    attr.type = dup_view(view_substr(rest, 0, space));
                    rem = trim_view(view_after(rest, space + 1));
                    name_end = find_char(rem, ' ', 0);
                    if (name_end == SIZE_MAX) {
                        attr.name = dup_view(rem);
                        attr.keys = dup_cstr("");
                    } else {
                        attr.name = dup_view(view_substr(rem, 0, name_end));
                        attr.keys = dup_view(trim_view(view_after(rem, name_end + 1)));
                    }
                }
                free(cleaned);
                if (!attr.name || !attr.type || !attr.keys ||
                    !tinta_vec_push(&TINTA_VEC_AT(TintaVec, attrs, open_block), &attr)) {
                    free(attr.type);
                    free(attr.name);
                    free(attr.keys);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
            }
            continue;
        }
        if (starts_with_word(line, "direction", NULL)) continue;
        if (line.len && line.data[line.len - 1] == '{') {
            View name = entity_name(trim_view(view_substr(line, 0, line.len - 1)));
            TintaVec empty;
            if (!name.len) {
                builder_fail(&b, "Entity block without a name");
                goto done;
            }
            if (!graph_ensure(&g, name, name, &open_block)) {
                builder_fail(&b, "Too many diagram items");
                goto done;
            }
            while (attrs.len < g.nodes.len) {
                tinta_vec_init(&empty, sizeof(ErAttribute));
                tinta_vec_push(&attrs, &empty);
            }
            continue;
        }
        {
            size_t line_pos = SIZE_MAX;
            bool dashed = false;
            size_t k;
            for (k = 0; k + 1 < line.len; k++) {
                if ((line.data[k] == '-' && line.data[k + 1] == '-') ||
                    (line.data[k] == '.' && line.data[k + 1] == '.')) {
                    if (k > 0 && is_card_char(line.data[k - 1])) {
                        line_pos = k;
                        dashed = line.data[k] == '.';
                        break;
                    }
                }
            }
            if (line_pos != SIZE_MAX) {
                size_t line_end = line_pos;
                size_t left_start = line_pos;
                size_t right_end;
                View left_card, right_card, left_id, remainder, right_id;
                char *label = NULL;
                size_t from, to, colon;
                ExtDecor decor;
                while (line_end < line.len &&
                       (line.data[line_end] == '-' || line.data[line_end] == '.'))
                    line_end++;
                while (left_start > 0 && is_card_char(line.data[left_start - 1])) left_start--;
                right_end = line_end;
                while (right_end < line.len && is_card_char(line.data[right_end])) right_end++;
                left_card = view_substr(line, left_start, line_pos - left_start);
                right_card = view_substr(line, line_end, right_end - line_end);
                left_id = entity_name(view_substr(line, 0, left_start));
                remainder = view_after(line, right_end);
                colon = find_char(remainder, ':', 0);
                if (colon != SIZE_MAX) {
                    right_id = entity_name(view_substr(remainder, 0, colon));
                    label = clean_label(trim_view(view_after(remainder, colon + 1)));
                    if (label && strlen(label) >= 2 && label[0] == '"' &&
                        label[strlen(label) - 1] == '"') {
                        char *inner = clean_label(view_make(label + 1, strlen(label) - 2));
                        free(label);
                        label = inner;
                    }
                } else {
                    right_id = entity_name(remainder);
                }
                if (!left_id.len || !right_id.len) {
                    free(label);
                    builder_fail(&b, "Relationship needs two entities");
                    goto done;
                }
                if (!graph_ensure(&g, left_id, left_id, &from) ||
                    !graph_ensure(&g, right_id, right_id, &to)) {
                    free(label);
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                while (attrs.len < g.nodes.len) {
                    TintaVec empty;
                    tinta_vec_init(&empty, sizeof(ErAttribute));
                    tinta_vec_push(&attrs, &empty);
                }
                if (!graph_add_edge(&g, from, to, label ? label : "")) {
                    free(label);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                free(label);
                memset(&decor, 0, sizeof(decor));
                decor.at_from = cardinality_marker(left_card);
                decor.at_to = cardinality_marker(right_card);
                decor.dashed = dashed;
                tinta_vec_push(&decors, &decor);
                continue;
            }
        }
        {
            View name = entity_name(line);
            if (name.len && find_char(name, ' ', 0) == SIZE_MAX) {
                size_t dummy;
                TintaVec empty;
                if (!graph_ensure(&g, name, name, &dummy)) {
                    builder_fail(&b, "Too many diagram items");
                    goto done;
                }
                while (attrs.len < g.nodes.len) {
                    tinta_vec_init(&empty, sizeof(ErAttribute));
                    tinta_vec_push(&attrs, &empty);
                }
                continue;
            }
        }
        builder_fail(&b, "Unsupported ER statement");
        goto done;
    }
    if (!g.nodes.len) {
        builder_fail(&b, "No entities");
        goto done;
    }
    while (attrs.len < g.nodes.len) {
        TintaVec empty;
        tinta_vec_init(&empty, sizeof(ErAttribute));
        tinta_vec_push(&attrs, &empty);
    }
    measured = (MeasuredEntity *)calloc(g.nodes.len, sizeof(MeasuredEntity));
    sizes = (ExtSize *)calloc(g.nodes.len, sizeof(ExtSize));
    if (!measured || !sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < g.nodes.len; i++) {
        MeasuredEntity *ent = &measured[i];
        TintaVec *list = TINTA_VEC_PTR(TintaVec, attrs, i);
        float width, height;
        size_t r;
        ent->title = measure_text(&b, TINTA_VEC_AT(char *, g.nodes, i), &title_style, 0.0f);
        width = ent->title.w;
        height = ent->title.h + 12.0f * b.scale;
        for (r = 0; r < list->len; r++) {
            ErAttribute *a = TINTA_VEC_PTR(ErAttribute, *list, r);
            TintaMermaidExtSize ts = measure_text(&b, a->type, &attr_style, 0.0f);
            TintaMermaidExtSize ns = measure_text(&b, a->name, &attr_style, 0.0f);
            TintaMermaidExtSize ks = measure_text(&b, a->keys, &key_style, 0.0f);
            ent->type_w = maxf(ent->type_w, ts.w);
            ent->name_w = maxf(ent->name_w, ns.w);
            ent->keys_w = maxf(ent->keys_w, ks.w);
            ent->row_h = maxf(ent->row_h, maxf(ts.h, maxf(ns.h, ks.h)) + 6.0f * b.scale);
        }
        if (list->len) {
            float rows_w = ent->type_w + ent->name_w + ent->keys_w;
            if (ent->type_w > 0.0f) rows_w += 10.0f * b.scale;
            if (ent->keys_w > 0.0f) rows_w += 10.0f * b.scale;
            width = maxf(width, rows_w);
            height += (float)list->len * ent->row_h;
        }
        sizes[i].w = maxf(90.0f * b.scale, width + 20.0f * b.scale);
        sizes[i].h = height;
    }
    if (!graph_layout_and_edges(&b, &g, sizes, (ExtDecor *)decors.data, 48.0f * b.scale,
                                72.0f * b.scale, &rects, &ranks, &max_right, &max_bottom))
        goto done;
    for (i = 0; i < g.nodes.len; i++) {
        const ExtRect *rect = &rects[i];
        MeasuredEntity *ent = &measured[i];
        TintaVec *list = TINTA_VEC_PTR(TintaVec, attrs, i);
        TintaMermaidPrim box = prim_zero();
        TintaMermaidPrim band = prim_zero();
        TintaMermaidPrim title = prim_zero();
        float title_h = ent->title.h + 12.0f * b.scale;
        float y, type_x, name_x;
        size_t row;
        box.type = TINTA_MERMAID_PRIM_RECT;
        box.x1 = rect->left;
        box.y1 = rect->top;
        box.x2 = rect->right;
        box.y2 = rect->bottom;
        box.fill = TINTA_MERMAID_ROLE_FILL;
        box.stroke = TINTA_MERMAID_ROLE_STROKE;
        box.stroke_width = 1.5f * b.scale;
        if (!push_prim(&b, &box)) goto done;
        band.type = TINTA_MERMAID_PRIM_RECT;
        band.x1 = rect->left;
        band.y1 = rect->top;
        band.x2 = rect->right;
        band.y2 = rect->top + title_h;
        band.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
        band.stroke = TINTA_MERMAID_ROLE_STROKE;
        band.stroke_width = 1.0f * b.scale;
        if (!push_prim(&b, &band)) goto done;
        title.type = TINTA_MERMAID_PRIM_TEXT;
        title.style = title_style;
        title.fill = TINTA_MERMAID_ROLE_TEXT;
        title.x1 = rect->left;
        title.y1 = rect->top;
        title.x2 = rect->right;
        title.y2 = rect->top + title_h;
        if (!prim_set_text(&title, TINTA_VEC_AT(char *, g.nodes, i)) || !push_prim(&b, &title))
            goto done;
        y = rect->top + title_h;
        type_x = rect->left + 10.0f * b.scale;
        name_x = type_x + ent->type_w + (ent->type_w > 0.0f ? 10.0f * b.scale : 0.0f);
        for (row = 0; row < list->len; row++) {
            ErAttribute *a = TINTA_VEC_PTR(ErAttribute, *list, row);
            if (row > 0) {
                TintaMermaidPrim sep = prim_zero();
                sep.type = TINTA_MERMAID_PRIM_LINE;
                sep.x1 = rect->left;
                sep.y1 = y;
                sep.x2 = rect->right;
                sep.y2 = y;
                sep.stroke = TINTA_MERMAID_ROLE_MUTED;
                sep.stroke_width = 0.6f * b.scale;
                if (!push_prim(&b, &sep)) goto done;
            }
            if (a->type && a->type[0] && ent->type_w > 0.0f) {
                TintaMermaidPrim t = prim_zero();
                t.type = TINTA_MERMAID_PRIM_TEXT;
                t.style = attr_style;
                t.fill = TINTA_MERMAID_ROLE_MUTED;
                t.align_h = -1;
                t.x1 = type_x;
                t.y1 = y;
                t.x2 = type_x + ent->type_w;
                t.y2 = y + ent->row_h;
                if (!prim_set_text(&t, a->type) || !push_prim(&b, &t)) goto done;
            }
            if (a->name && a->name[0]) {
                TintaMermaidPrim t = prim_zero();
                t.type = TINTA_MERMAID_PRIM_TEXT;
                t.style = attr_style;
                t.fill = TINTA_MERMAID_ROLE_TEXT;
                t.align_h = -1;
                t.x1 = name_x;
                t.y1 = y;
                t.x2 = name_x + ent->name_w;
                t.y2 = y + ent->row_h;
                if (!prim_set_text(&t, a->name) || !push_prim(&b, &t)) goto done;
            }
            if (a->keys && a->keys[0] && ent->keys_w > 0.0f) {
                TintaMermaidPrim t = prim_zero();
                t.type = TINTA_MERMAID_PRIM_TEXT;
                t.style = key_style;
                t.fill = TINTA_MERMAID_ROLE_MUTED;
                t.align_h = -1;
                t.x1 = rect->right - 10.0f * b.scale - ent->keys_w;
                t.y1 = y;
                t.x2 = rect->right - 10.0f * b.scale;
                t.y2 = y + ent->row_h;
                if (!prim_set_text(&t, a->keys) || !push_prim(&b, &t)) goto done;
            }
            y += ent->row_h;
        }
    }
    built = builder_finish(&b, max_right + 8.0f * b.scale, max_bottom + 8.0f * b.scale);
    normalize_left(&built);
    free(measured);
    free(sizes);
    free(rects);
    free(ranks);
    for (i = 0; i < attrs.len; i++) {
        TintaVec *list = TINTA_VEC_PTR(TintaVec, attrs, i);
        size_t r;
        for (r = 0; r < list->len; r++) {
            ErAttribute *a = TINTA_VEC_PTR(ErAttribute, *list, r);
            free(a->type);
            free(a->name);
            free(a->keys);
        }
        tinta_vec_destroy(list);
    }
    tinta_vec_destroy(&attrs);
    decors_destroy(&decors);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(measured);
    free(sizes);
    free(rects);
    free(ranks);
    for (i = 0; i < attrs.len; i++) {
        TintaVec *list = TINTA_VEC_PTR(TintaVec, attrs, i);
        size_t r;
        for (r = 0; r < list->len; r++) {
            ErAttribute *a = TINTA_VEC_PTR(ErAttribute, *list, r);
            free(a->type);
            free(a->name);
            free(a->keys);
        }
        tinta_vec_destroy(list);
    }
    tinta_vec_destroy(&attrs);
    decors_destroy(&decors);
    graph_destroy(&g);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

/* -------------------------------------------------------------------------- */
/* Remaining family builders + public API                                     */
/* -------------------------------------------------------------------------- */

static long long civil_days(int y, int m, int d) {
    long long era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + (long long)doe - 719468LL;
}

static void civil_from_days(long long z, int *y, unsigned *m, unsigned *d) {
    long long era, year;
    unsigned doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    year = (long long)yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : (unsigned)-9);
    *y = (int)(year + (*m <= 2));
}

typedef struct DateFormat {
    int year_index, month_index, day_index;
    bool numeric;
} DateFormat;

static bool parse_date(View text, const DateFormat *fmt, double *out) {
    int numbers[3] = {0, 0, 0};
    int count = 0;
    size_t i = 0;
    if (fmt->numeric) return parse_double(text, out);
    while (i < text.len && count < 3) {
        if (isdigit((unsigned char)text.data[i])) {
            int value = 0;
            while (i < text.len && isdigit((unsigned char)text.data[i])) {
                value = value * 10 + (text.data[i] - '0');
                i++;
            }
            numbers[count++] = value;
        } else {
            i++;
        }
    }
    if (count != 3) return false;
    {
        int year = numbers[fmt->year_index];
        int month = numbers[fmt->month_index];
        int day = numbers[fmt->day_index];
        if (month < 1 || month > 12 || day < 1 || day > 31) return false;
        *out = (double)civil_days(year, month, day);
        return true;
    }
}

static bool parse_duration(View text, double *out) {
    char unit;
    double scale_d = 0.0, value = 0.0;
    if (text.len < 2) return false;
    unit = text.data[text.len - 1];
    if (unit == 'd') scale_d = 1.0;
    else if (unit == 'w') scale_d = 7.0;
    else if (unit == 'h') scale_d = 1.0 / 24.0;
    else if (unit == 'm') scale_d = 30.0;
    else return false;
    if (!parse_double(view_substr(text, 0, text.len - 1), &value)) return false;
    *out = value * scale_d;
    return true;
}

static bool parse_kv(View rest, TintaStringMap *map, TintaVec *keys, TintaVec *vals) {
    size_t position = 0;
    while (position < rest.len) {
        size_t colon, last_space;
        View key_v, value_v;
        char *key, *value;
        while (position < rest.len && (rest.data[position] == ' ' || rest.data[position] == '\t'))
            position++;
        colon = find_char(rest, ':', position);
        if (colon == SIZE_MAX) break;
        key_v = trim_view(view_substr(rest, position, colon - position));
        last_space = SIZE_MAX;
        {
            size_t s;
            for (s = 0; s < key_v.len; s++) {
                if (key_v.data[s] == ' ') last_space = s;
            }
        }
        if (last_space != SIZE_MAX) key_v = view_after(key_v, last_space + 1);
        position = colon + 1;
        while (position < rest.len && rest.data[position] == ' ') position++;
        if (position < rest.len && rest.data[position] == '"') {
            size_t close = find_char(rest, '"', position + 1);
            if (close == SIZE_MAX) break;
            value_v = view_substr(rest, position + 1, close - position - 1);
            position = close + 1;
        } else {
            size_t end = find_char(rest, ' ', position);
            if (end == SIZE_MAX) end = rest.len;
            value_v = view_substr(rest, position, end - position);
            position = end;
        }
        key = dup_view(key_v);
        value = dup_view(value_v);
        if (!key || !value || !tinta_vec_push(keys, &key) || !tinta_vec_push(vals, &value) ||
            !tinta_map_set(map, key, strlen(key), vals->len - 1)) {
            free(key);
            free(value);
            return false;
        }
    }
    return true;
}

static const char *kv_get(TintaStringMap *map, TintaVec *vals, const char *key) {
    size_t idx;
    if (!tinta_map_get(map, key, strlen(key), &idx)) return NULL;
    return TINTA_VEC_AT(char *, *vals, idx);
}

typedef struct GitCommit {
    size_t seq, lane;
    char *id;
    char *tag;
    bool merge, highlight, dashed_parent;
    size_t parent, merge_parent;
} GitCommit;

typedef struct GitBranch {
    char *name;
    size_t lane, tip;
} GitBranch;

static TintaMermaidBuilt build_git(const char *source, size_t length,
                                   TintaMermaidMeasureFn measure, void *ctx,
                                   float scale) {
    ExtBuilder b;
    TintaVec lines, commits, branches, kv_keys, kv_vals;
    TintaStringMap branch_ids, commit_ids, kv;
    size_t current = 0;
    int anonymous = 0;
    bool saw_header = false;
    size_t i;
    GitBranch main_b;
    TintaMermaidTextStyle id_style = style_make(0.8f, false, false, true);
    TintaMermaidTextStyle tag_style = style_make(0.8f, false, false, false);
    TintaMermaidTextStyle branch_style = style_make(0.85f, true, false, false);
    float branch_label_w = 0.0f, left, top, max_bottom = 0.0f;
    TintaMermaidExtSize *branch_sizes = NULL;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&commits, sizeof(GitCommit));
    tinta_vec_init(&branches, sizeof(GitBranch));
    tinta_vec_init(&kv_keys, sizeof(char *));
    tinta_vec_init(&kv_vals, sizeof(char *));
    tinta_map_init(&branch_ids);
    tinta_map_init(&commit_ids);
    tinta_map_init(&kv);
    memset(&main_b, 0, sizeof(main_b));
    main_b.name = dup_cstr("main");
    main_b.tip = SIZE_MAX;
    tinta_vec_push(&branches, &main_b);
    tinta_map_set(&branch_ids, "main", 4, 0);
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "gitGraph", &rest)) {
                builder_fail(&b, "Expected gitGraph header");
                goto done;
            }
            rest = trim_view(rest);
            if (rest.len && !view_eq_text(rest, "LR:") && !view_eq_text(rest, "LR")) {
                builder_fail(&b, "Only left-to-right git graphs are supported");
                goto done;
            }
            saw_header = true;
            continue;
        }
        free_string_vec(&kv_keys);
        free_string_vec(&kv_vals);
        tinta_vec_init(&kv_keys, sizeof(char *));
        tinta_vec_init(&kv_vals, sizeof(char *));
        tinta_map_destroy(&kv);
        tinta_map_init(&kv);
        if (starts_with_word(line, "commit", &rest)) {
            GitCommit c;
            const char *id, *tag, *type;
            if (!parse_kv(rest, &kv, &kv_keys, &kv_vals)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            memset(&c, 0, sizeof(c));
            c.seq = commits.len;
            c.lane = TINTA_VEC_AT(GitBranch, branches, current).lane;
            c.parent = TINTA_VEC_AT(GitBranch, branches, current).tip;
            c.merge_parent = SIZE_MAX;
            id = kv_get(&kv, &kv_vals, "id");
            tag = kv_get(&kv, &kv_vals, "tag");
            type = kv_get(&kv, &kv_vals, "type");
            c.highlight = type && strcmp(type, "HIGHLIGHT") == 0;
            if (id) c.id = dup_cstr(id);
            else {
                char buf[16];
                snprintf(buf, sizeof(buf), "%d", ++anonymous);
                c.id = dup_cstr(buf);
            }
            c.tag = dup_cstr(tag ? tag : "");
            if (!check_item_limit(&b, commits.len + 1) || !c.id || !c.tag ||
                !tinta_vec_push(&commits, &c)) {
                free(c.id);
                free(c.tag);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            TINTA_VEC_AT(GitBranch, branches, current).tip = commits.len - 1;
            tinta_map_set(&commit_ids, c.id, strlen(c.id), commits.len - 1);
            continue;
        }
        if (starts_with_word(line, "branch", &rest)) {
            size_t order = find_text(rest, "order:", 0);
            View name = trim_view(order == SIZE_MAX ? rest : view_substr(rest, 0, order));
            size_t found;
            if (!name.len) {
                builder_fail(&b, "branch needs a name");
                goto done;
            }
            if (!tinta_map_get(&branch_ids, name.data, name.len, &found)) {
                GitBranch br;
                memset(&br, 0, sizeof(br));
                br.name = dup_view(name);
                br.lane = branches.len;
                br.tip = TINTA_VEC_AT(GitBranch, branches, current).tip;
                if (!br.name || !tinta_vec_push(&branches, &br) ||
                    !tinta_map_set(&branch_ids, name.data, name.len, branches.len - 1)) {
                    free(br.name);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                found = branches.len - 1;
            }
            current = found;
            continue;
        }
        if (starts_with_word(line, "checkout", &rest) ||
            starts_with_word(line, "switch", &rest)) {
            View name = trim_view(rest);
            size_t found;
            if (!tinta_map_get(&branch_ids, name.data, name.len, &found)) {
                builder_fail(&b, "checkout of unknown branch");
                goto done;
            }
            current = found;
            continue;
        }
        if (starts_with_word(line, "merge", &rest)) {
            View name = trim_view(rest);
            size_t space = find_char(name, ' ', 0);
            size_t found, other;
            GitCommit c;
            const char *id, *tag;
            if (!parse_kv(rest, &kv, &kv_keys, &kv_vals)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            if (space != SIZE_MAX) name = trim_view(view_substr(name, 0, space));
            if (!tinta_map_get(&branch_ids, name.data, name.len, &found)) {
                builder_fail(&b, "merge of unknown branch");
                goto done;
            }
            other = TINTA_VEC_AT(GitBranch, branches, found).tip;
            memset(&c, 0, sizeof(c));
            c.seq = commits.len;
            c.lane = TINTA_VEC_AT(GitBranch, branches, current).lane;
            c.merge = true;
            c.parent = TINTA_VEC_AT(GitBranch, branches, current).tip;
            c.merge_parent = other;
            id = kv_get(&kv, &kv_vals, "id");
            tag = kv_get(&kv, &kv_vals, "tag");
            if (id) c.id = dup_cstr(id);
            else {
                char buf[16];
                snprintf(buf, sizeof(buf), "%d", ++anonymous);
                c.id = dup_cstr(buf);
            }
            c.tag = dup_cstr(tag ? tag : "");
            if (!c.id || !c.tag || !tinta_vec_push(&commits, &c)) {
                free(c.id);
                free(c.tag);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            TINTA_VEC_AT(GitBranch, branches, current).tip = commits.len - 1;
            tinta_map_set(&commit_ids, c.id, strlen(c.id), commits.len - 1);
            continue;
        }
        if (starts_with_word(line, "cherry-pick", &rest)) {
            GitCommit c;
            const char *id, *tag;
            size_t from = SIZE_MAX;
            TintaStr8 display;
            if (!parse_kv(rest, &kv, &kv_keys, &kv_vals)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            id = kv_get(&kv, &kv_vals, "id");
            tag = kv_get(&kv, &kv_vals, "tag");
            if (id) tinta_map_get(&commit_ids, id, strlen(id), &from);
            memset(&c, 0, sizeof(c));
            c.seq = commits.len;
            c.lane = TINTA_VEC_AT(GitBranch, branches, current).lane;
            c.parent = TINTA_VEC_AT(GitBranch, branches, current).tip;
            c.merge_parent = from;
            c.dashed_parent = from != SIZE_MAX;
            tinta_str8_init(&display);
            if (id) {
                tinta_str8_append(&display, id, strlen(id));
                tinta_str8_append_char(&display, '\'');
            }
            c.id = display.data;
            c.tag = dup_cstr(tag ? tag : "");
            if (!c.id || !c.tag || !tinta_vec_push(&commits, &c)) {
                free(c.id);
                free(c.tag);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            TINTA_VEC_AT(GitBranch, branches, current).tip = commits.len - 1;
            tinta_map_set(&commit_ids, c.id, strlen(c.id), commits.len - 1);
            continue;
        }
        builder_fail(&b, "Unsupported gitGraph statement");
        goto done;
    }
    if (!commits.len) {
        builder_fail(&b, "No commits");
        goto done;
    }
    branch_sizes = (TintaMermaidExtSize *)calloc(branches.len, sizeof(TintaMermaidExtSize));
    if (!branch_sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < branches.len; i++) {
        branch_sizes[i] =
            measure_text(&b, TINTA_VEC_AT(GitBranch, branches, i).name, &branch_style, 0.0f);
        branch_label_w = maxf(branch_label_w, branch_sizes[i].w + 16.0f * b.scale);
    }
    left = branch_label_w + 16.0f * b.scale;
    top = 26.0f * b.scale;
    for (i = 0; i < commits.len; i++) {
        GitCommit *c = TINTA_VEC_PTR(GitCommit, commits, i);
        float x = left + ((float)c->seq + 0.5f) * 46.0f * b.scale;
        float y = top + ((float)c->lane + 0.5f) * 44.0f * b.scale;
        size_t pass;
        for (pass = 0; pass < 2; pass++) {
            size_t parent = pass ? c->merge_parent : c->parent;
            bool dashed = pass && c->dashed_parent;
            GitCommit *p;
            float px, py;
            int lane;
            if (parent == SIZE_MAX) continue;
            p = TINTA_VEC_PTR(GitCommit, commits, parent);
            px = left + ((float)p->seq + 0.5f) * 46.0f * b.scale;
            py = top + ((float)p->lane + 0.5f) * 44.0f * b.scale;
            lane = (int)(p->lane > c->lane ? p->lane : c->lane);
            if (p->lane == c->lane) {
                TintaMermaidPrim seg = prim_zero();
                seg.type = TINTA_MERMAID_PRIM_LINE;
                seg.x1 = px;
                seg.y1 = py;
                seg.x2 = x;
                seg.y2 = y;
                seg.stroke = TINTA_MERMAID_ROLE_SERIES;
                seg.series_index = lane;
                seg.stroke_width = 2.2f * b.scale;
                seg.dashed = dashed;
                if (!push_prim(&b, &seg)) goto done;
            } else {
                float bend = x - 46.0f * 0.5f * b.scale;
                TintaMermaidPrim a = prim_zero(), cseg = prim_zero();
                a.type = TINTA_MERMAID_PRIM_LINE;
                a.x1 = px;
                a.y1 = py;
                a.x2 = bend;
                a.y2 = py;
                a.stroke = TINTA_MERMAID_ROLE_SERIES;
                a.series_index = lane;
                a.stroke_width = 2.2f * b.scale;
                a.dashed = dashed;
                cseg = a;
                cseg.x1 = bend;
                cseg.y1 = py;
                cseg.x2 = x;
                cseg.y2 = y;
                if (!push_prim(&b, &a) || !push_prim(&b, &cseg)) goto done;
            }
        }
    }
    for (i = 0; i < commits.len; i++) {
        GitCommit *c = TINTA_VEC_PTR(GitCommit, commits, i);
        float x = left + ((float)c->seq + 0.5f) * 46.0f * b.scale;
        float y = top + ((float)c->lane + 0.5f) * 44.0f * b.scale;
        float radius = 7.0f * b.scale;
        TintaMermaidPrim dot = prim_zero();
        dot.type = TINTA_MERMAID_PRIM_ELLIPSE;
        dot.x1 = x - radius;
        dot.y1 = y - radius;
        dot.x2 = x + radius;
        dot.y2 = y + radius;
        dot.fill = TINTA_MERMAID_ROLE_SERIES;
        dot.series_index = (int)c->lane;
        if (c->highlight) {
            dot.stroke = TINTA_MERMAID_ROLE_TEXT;
            dot.stroke_width = 2.0f * b.scale;
        }
        if (!push_prim(&b, &dot)) goto done;
        if (c->merge) {
            TintaMermaidPrim inner = prim_zero();
            float ir = radius * 0.45f;
            inner.type = TINTA_MERMAID_PRIM_ELLIPSE;
            inner.x1 = x - ir;
            inner.y1 = y - ir;
            inner.x2 = x + ir;
            inner.y2 = y + ir;
            inner.fill = TINTA_MERMAID_ROLE_BACKGROUND;
            if (!push_prim(&b, &inner)) goto done;
        }
        if (c->id && c->id[0]) {
            TintaMermaidExtSize size = measure_text(&b, c->id, &id_style, 0.0f);
            TintaMermaidPrim idp = prim_zero();
            idp.type = TINTA_MERMAID_PRIM_TEXT;
            idp.style = id_style;
            idp.fill = TINTA_MERMAID_ROLE_MUTED;
            idp.x1 = x - size.w * 0.5f - 2.0f;
            idp.y1 = y + radius + 3.0f * b.scale;
            idp.x2 = x + size.w * 0.5f + 2.0f;
            idp.y2 = idp.y1 + size.h;
            max_bottom = maxf(max_bottom, idp.y2);
            if (!prim_set_text(&idp, c->id) || !push_prim(&b, &idp)) goto done;
        }
        if (c->tag && c->tag[0]) {
            TintaMermaidExtSize size = measure_text(&b, c->tag, &tag_style, 0.0f);
            TintaMermaidPrim chip = prim_zero();
            TintaMermaidPrim tagp = prim_zero();
            chip.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            chip.radius = 4.0f * b.scale;
            chip.x1 = x - size.w * 0.5f - 6.0f * b.scale;
            chip.y1 = y - radius - size.h - 9.0f * b.scale;
            chip.x2 = x + size.w * 0.5f + 6.0f * b.scale;
            chip.y2 = y - radius - 3.0f * b.scale;
            chip.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
            chip.stroke = TINTA_MERMAID_ROLE_STROKE;
            chip.stroke_width = 1.0f * b.scale;
            if (!push_prim(&b, &chip)) goto done;
            tagp.type = TINTA_MERMAID_PRIM_TEXT;
            tagp.style = tag_style;
            tagp.fill = TINTA_MERMAID_ROLE_TEXT;
            tagp.x1 = chip.x1;
            tagp.y1 = chip.y1;
            tagp.x2 = chip.x2;
            tagp.y2 = chip.y2;
            if (!prim_set_text(&tagp, c->tag) || !push_prim(&b, &tagp)) goto done;
        }
        max_bottom = maxf(max_bottom, y + radius);
    }
    for (i = 0; i < branches.len; i++) {
        GitBranch *br = TINTA_VEC_PTR(GitBranch, branches, i);
        bool has = false;
        size_t c;
        float y;
        TintaMermaidPrim chip, namep;
        for (c = 0; c < commits.len; c++) {
            if (TINTA_VEC_AT(GitCommit, commits, c).lane == br->lane) {
                has = true;
                break;
            }
        }
        if (!has) continue;
        y = top + ((float)br->lane + 0.5f) * 44.0f * b.scale;
        chip = prim_zero();
        chip.type = TINTA_MERMAID_PRIM_ROUNDRECT;
        chip.radius = 4.0f * b.scale;
        chip.x1 = 2.0f;
        chip.y1 = y - branch_sizes[i].h * 0.5f - 3.0f * b.scale;
        chip.x2 = 2.0f + branch_sizes[i].w + 12.0f * b.scale;
        chip.y2 = y + branch_sizes[i].h * 0.5f + 3.0f * b.scale;
        chip.fill = TINTA_MERMAID_ROLE_SERIES_SOFT;
        chip.series_index = (int)br->lane;
        chip.stroke = TINTA_MERMAID_ROLE_SERIES;
        chip.stroke_width = 1.0f * b.scale;
        if (!push_prim(&b, &chip)) goto done;
        namep = prim_zero();
        namep.type = TINTA_MERMAID_PRIM_TEXT;
        namep.style = branch_style;
        namep.fill = TINTA_MERMAID_ROLE_TEXT;
        namep.x1 = chip.x1;
        namep.y1 = chip.y1;
        namep.x2 = chip.x2;
        namep.y2 = chip.y2;
        if (!prim_set_text(&namep, br->name) || !push_prim(&b, &namep)) goto done;
        max_bottom = maxf(max_bottom, chip.y2);
    }
    built = builder_finish(
        &b,
        left + ((float)commits.len - 0.5f) * 46.0f * b.scale + 46.0f * 0.5f * b.scale +
            8.0f * b.scale,
        max_bottom + 8.0f * b.scale);
    free(branch_sizes);
    for (i = 0; i < commits.len; i++) {
        free(TINTA_VEC_AT(GitCommit, commits, i).id);
        free(TINTA_VEC_AT(GitCommit, commits, i).tag);
    }
    for (i = 0; i < branches.len; i++) free(TINTA_VEC_AT(GitBranch, branches, i).name);
    tinta_vec_destroy(&commits);
    tinta_vec_destroy(&branches);
    free_string_vec(&kv_keys);
    free_string_vec(&kv_vals);
    tinta_map_destroy(&branch_ids);
    tinta_map_destroy(&commit_ids);
    tinta_map_destroy(&kv);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(branch_sizes);
    for (i = 0; i < commits.len; i++) {
        free(TINTA_VEC_AT(GitCommit, commits, i).id);
        free(TINTA_VEC_AT(GitCommit, commits, i).tag);
    }
    for (i = 0; i < branches.len; i++) free(TINTA_VEC_AT(GitBranch, branches, i).name);
    tinta_vec_destroy(&commits);
    tinta_vec_destroy(&branches);
    free_string_vec(&kv_keys);
    free_string_vec(&kv_vals);
    tinta_map_destroy(&branch_ids);
    tinta_map_destroy(&commit_ids);
    tinta_map_destroy(&kv);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct GanttTask {
    char *name;
    char *id;
    size_t section;
    double start, finish;
    bool done, active, crit, milestone;
} GanttTask;

static TintaMermaidBuilt build_gantt(const char *source, size_t length,
                                     TintaMermaidMeasureFn measure, void *ctx,
                                     float scale) {
    ExtBuilder b;
    TintaVec lines, sections, tasks;
    TintaStringMap task_ids;
    DateFormat date_fmt;
    double cursor = 0.0;
    bool have_cursor = false, saw_header = false;
    char *title = NULL;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle section_style = style_make(0.9f, true, false, false);
    TintaMermaidTextStyle task_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle axis_style = style_make(0.75f, false, false, false);
    double min_day, max_day, span;
    float gutter = 0.0f, chart_w, day_w, y, chart_top, row_stride, chart_bottom;
    TintaMermaidBuilt built;
    memset(&date_fmt, 0, sizeof(date_fmt));
    date_fmt.month_index = 1;
    date_fmt.day_index = 2;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&sections, sizeof(char *));
    tinta_vec_init(&tasks, sizeof(GanttTask));
    tinta_map_init(&task_ids);
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "gantt", NULL)) {
                builder_fail(&b, "Expected gantt header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "dateFormat", &rest)) {
            if (view_eq_text(rest, "X") || view_eq_text(rest, "x")) {
                date_fmt.numeric = true;
                continue;
            }
            {
                size_t year_at = find_char(rest, 'Y', 0);
                size_t month_at = find_char(rest, 'M', 0);
                size_t day_at = find_char(rest, 'D', 0);
                size_t order[3];
                int pos[3];
                int a, j;
                if (year_at == SIZE_MAX || month_at == SIZE_MAX || day_at == SIZE_MAX) {
                    builder_fail(&b, "Unsupported dateFormat");
                    goto done;
                }
                order[0] = year_at;
                order[1] = month_at;
                order[2] = day_at;
                for (a = 0; a < 3; a++) {
                    pos[a] = 0;
                    for (j = 0; j < 3; j++) {
                        if (order[j] < order[a]) pos[a]++;
                    }
                }
                date_fmt.year_index = pos[0];
                date_fmt.month_index = pos[1];
                date_fmt.day_index = pos[2];
            }
            continue;
        }
        if (starts_with_word(line, "axisFormat", &rest) ||
            starts_with_word(line, "excludes", &rest) ||
            starts_with_word(line, "tickInterval", &rest) ||
            starts_with_word(line, "todayMarker", &rest) ||
            starts_with_word(line, "weekday", &rest))
            continue;
        if (starts_with_word(line, "section", &rest)) {
            char *sec = clean_label(rest);
            if (!sec || !tinta_vec_push(&sections, &sec)) {
                free(sec);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        {
            size_t colon = rfind_char(line, ':');
            GanttTask task;
            TintaVec parts;
            size_t index = 0;
            double parsed = 0.0;
            bool have_start = false;
            if (colon == SIZE_MAX || colon == 0) {
                builder_fail(&b, "Unsupported gantt statement");
                goto done;
            }
            memset(&task, 0, sizeof(task));
            task.name = clean_label(trim_view(view_substr(line, 0, colon)));
            task.section = sections.len ? sections.len - 1 : 0;
            tinta_vec_init(&parts, sizeof(View));
            {
                View rem = view_after(line, colon + 1);
                size_t pos = 0;
                while (pos <= rem.len) {
                    size_t comma = find_char(rem, ',', pos);
                    View part;
                    if (comma == SIZE_MAX) comma = rem.len;
                    part = trim_view(view_substr(rem, pos, comma - pos));
                    if (part.len) tinta_vec_push(&parts, &part);
                    if (comma == rem.len) break;
                    pos = comma + 1;
                }
            }
            while (index < parts.len) {
                View p = TINTA_VEC_AT(View, parts, index);
                if (view_eq_text(p, "done")) task.done = true;
                else if (view_eq_text(p, "active")) task.active = true;
                else if (view_eq_text(p, "crit")) task.crit = true;
                else if (view_eq_text(p, "milestone")) task.milestone = true;
                else break;
                index++;
            }
            if (index < parts.len && !parse_date(TINTA_VEC_AT(View, parts, index), &date_fmt, &parsed) &&
                !parse_duration(TINTA_VEC_AT(View, parts, index), &parsed) &&
                !(TINTA_VEC_AT(View, parts, index).len >= 6 &&
                  memcmp(TINTA_VEC_AT(View, parts, index).data, "after ", 6) == 0) &&
                parts.len - index >= 2) {
                task.id = dup_view(TINTA_VEC_AT(View, parts, index));
                index++;
            }
            if (index < parts.len) {
                View p = TINTA_VEC_AT(View, parts, index);
                if (parse_date(p, &date_fmt, &task.start)) {
                    have_start = true;
                    index++;
                } else if (p.len >= 6 && memcmp(p.data, "after ", 6) == 0) {
                    View ids = trim_view(view_after(p, 6));
                    double latest = have_cursor ? cursor : 0.0;
                    size_t pos = 0;
                    while (pos <= ids.len) {
                        size_t sp = find_char(ids, ' ', pos);
                        View one;
                        size_t found;
                        if (sp == SIZE_MAX) sp = ids.len;
                        one = trim_view(view_substr(ids, pos, sp - pos));
                        if (tinta_map_get(&task_ids, one.data, one.len, &found)) {
                            latest = TINTA_VEC_AT(GanttTask, tasks, found).finish > latest
                                         ? TINTA_VEC_AT(GanttTask, tasks, found).finish
                                         : latest;
                        }
                        if (sp == ids.len) break;
                        pos = sp + 1;
                    }
                    task.start = latest;
                    have_start = true;
                    index++;
                }
            }
            if (!have_start) {
                if (!have_cursor) {
                    tinta_vec_destroy(&parts);
                    free(task.name);
                    free(task.id);
                    builder_fail(&b, "First task needs a start date");
                    goto done;
                }
                task.start = cursor;
            }
            if (index < parts.len) {
                double end_v = 0.0;
                if (parse_date(TINTA_VEC_AT(View, parts, index), &date_fmt, &end_v))
                    task.finish = end_v;
                else if (parse_duration(TINTA_VEC_AT(View, parts, index), &end_v))
                    task.finish = task.start + end_v;
                else {
                    tinta_vec_destroy(&parts);
                    free(task.name);
                    free(task.id);
                    builder_fail(&b, "Bad task end");
                    goto done;
                }
            } else {
                task.finish = task.start;
            }
            tinta_vec_destroy(&parts);
            if (task.milestone) task.finish = task.start;
            if (task.finish < task.start) {
                double tmp = task.finish;
                task.finish = task.start;
                task.start = tmp;
            }
            cursor = task.finish;
            have_cursor = true;
            if (!check_item_limit(&b, tasks.len + 1) || !task.name || !tinta_vec_push(&tasks, &task)) {
                free(task.name);
                free(task.id);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            if (task.id && task.id[0])
                tinta_map_set(&task_ids, task.id, strlen(task.id), tasks.len - 1);
        }
    }
    if (!tasks.len) {
        builder_fail(&b, "No tasks");
        goto done;
    }
    if (!sections.len) {
        char *empty = dup_cstr("");
        tinta_vec_push(&sections, &empty);
    }
    min_day = TINTA_VEC_AT(GanttTask, tasks, 0).start;
    max_day = TINTA_VEC_AT(GanttTask, tasks, 0).finish;
    for (i = 0; i < tasks.len; i++) {
        GanttTask *t = TINTA_VEC_PTR(GanttTask, tasks, i);
        if (t->start < min_day) min_day = t->start;
        if (t->finish > max_day) max_day = t->finish;
    }
    span = max_day - min_day;
    if (span < 1.0) span = 1.0;
    min_day -= span * 0.02;
    max_day += span * 0.04;
    span = max_day - min_day;
    for (i = 0; i < sections.len; i++) {
        gutter = maxf(gutter, measure_text(&b, TINTA_VEC_AT(char *, sections, i),
                                          &section_style, 0.0f).w);
    }
    gutter += 20.0f * b.scale;
    chart_w = 640.0f * b.scale;
    day_w = chart_w / (float)span;
    y = 4.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        TintaMermaidPrim text = prim_zero();
        text.type = TINTA_MERMAID_PRIM_TEXT;
        text.style = title_style;
        text.fill = TINTA_MERMAID_ROLE_TEXT;
        text.x1 = gutter;
        text.y1 = y;
        text.x2 = gutter + chart_w;
        text.y2 = y + sz.h;
        if (!prim_set_text(&text, title) || !push_prim(&b, &text)) goto done;
        y += sz.h + 10.0f * b.scale;
    }
    chart_top = y;
    row_stride = 32.0f * b.scale;
    chart_bottom = chart_top + (float)tasks.len * row_stride;
    if (date_fmt.numeric) {
        double rough = span / 8.0;
        double mag = pow(10.0, floor(log10(rough > 1e-6 ? rough : 1e-6)));
        double norm = rough / mag;
        double step = (norm <= 1.0 ? 1.0 : norm <= 2.0 ? 2.0 : norm <= 5.0 ? 5.0 : 10.0) * mag;
        double first = ceil(min_day / step) * step;
        double value;
        for (value = first; value <= max_day + step * 0.001; value += step) {
            float x = gutter + (float)(value - min_day) * day_w;
            TintaMermaidPrim grid = prim_zero();
            char buf[32];
            TintaMermaidExtSize sz;
            TintaMermaidPrim label = prim_zero();
            if (x < gutter - 1.0f || x > gutter + chart_w + 1.0f) continue;
            grid.type = TINTA_MERMAID_PRIM_LINE;
            grid.x1 = x;
            grid.y1 = chart_top;
            grid.x2 = x;
            grid.y2 = chart_bottom + 4.0f * b.scale;
            grid.stroke = TINTA_MERMAID_ROLE_MUTED;
            grid.stroke_width = 0.5f * b.scale;
            if (!push_prim(&b, &grid)) goto done;
            snprintf(buf, sizeof(buf), "%g", value);
            sz = measure_text(&b, buf, &axis_style, 0.0f);
            label.type = TINTA_MERMAID_PRIM_TEXT;
            label.style = axis_style;
            label.fill = TINTA_MERMAID_ROLE_MUTED;
            label.x1 = x - sz.w * 0.5f - 2.0f;
            label.y1 = chart_bottom + 6.0f * b.scale;
            label.x2 = x + sz.w * 0.5f + 2.0f;
            label.y2 = label.y1 + sz.h;
            if (!prim_set_text(&label, buf) || !push_prim(&b, &label)) goto done;
        }
    } else {
        long long first_day = (long long)floor(min_day);
        long long last_day = (long long)ceil(max_day);
        int step = span <= 21 ? 1 : span <= 130 ? 7 : 0;
        long long day;
        for (day = first_day; day <= last_day; day++) {
            int year;
            unsigned month, dom;
            bool tick;
            float x;
            TintaMermaidPrim grid, label;
            char buf[16];
            TintaMermaidExtSize sz;
            civil_from_days(day, &year, &month, &dom);
            if (step == 0) tick = dom == 1;
            else if (step == 7) tick = (day % 7) == 4;
            else tick = true;
            if (!tick) continue;
            x = gutter + (float)((double)day - min_day) * day_w;
            if (x < gutter - 1.0f || x > gutter + chart_w + 1.0f) continue;
            grid = prim_zero();
            grid.type = TINTA_MERMAID_PRIM_LINE;
            grid.x1 = x;
            grid.y1 = chart_top;
            grid.x2 = x;
            grid.y2 = chart_bottom + 4.0f * b.scale;
            grid.stroke = TINTA_MERMAID_ROLE_MUTED;
            grid.stroke_width = 0.5f * b.scale;
            if (!push_prim(&b, &grid)) goto done;
            if (step == 0) snprintf(buf, sizeof(buf), "%04d-%02u", year, month);
            else snprintf(buf, sizeof(buf), "%02u-%02u", month, dom);
            sz = measure_text(&b, buf, &axis_style, 0.0f);
            label = prim_zero();
            label.type = TINTA_MERMAID_PRIM_TEXT;
            label.style = axis_style;
            label.fill = TINTA_MERMAID_ROLE_MUTED;
            label.x1 = x - sz.w * 0.5f - 2.0f;
            label.y1 = chart_bottom + 6.0f * b.scale;
            label.x2 = x + sz.w * 0.5f + 2.0f;
            label.y2 = label.y1 + sz.h;
            if (!prim_set_text(&label, buf) || !push_prim(&b, &label)) goto done;
        }
    }
    {
        size_t last_sec = SIZE_MAX;
        for (i = 0; i < tasks.len; i++) {
            GanttTask *t = TINTA_VEC_PTR(GanttTask, tasks, i);
            float row_top = chart_top + (float)i * row_stride;
            if (t->section != last_sec) {
                size_t rows = 0, j;
                TintaMermaidPrim band = prim_zero();
                last_sec = t->section;
                for (j = i; j < tasks.len && TINTA_VEC_AT(GanttTask, tasks, j).section == t->section;
                     j++)
                    rows++;
                band.type = TINTA_MERMAID_PRIM_RECT;
                band.x1 = 0;
                band.y1 = row_top - 3.0f * b.scale;
                band.x2 = gutter + chart_w;
                band.y2 = row_top + (float)rows * row_stride - 3.0f * b.scale;
                band.fill = TINTA_MERMAID_ROLE_SERIES_SOFT;
                band.series_index = (int)t->section;
                if (!push_prim(&b, &band)) goto done;
                if (TINTA_VEC_AT(char *, sections, t->section)[0]) {
                    TintaMermaidExtSize sz = measure_text(
                        &b, TINTA_VEC_AT(char *, sections, t->section), &section_style, 0.0f);
                    TintaMermaidPrim label = prim_zero();
                    label.type = TINTA_MERMAID_PRIM_TEXT;
                    label.style = section_style;
                    label.fill = TINTA_MERMAID_ROLE_TEXT;
                    label.align_h = -1;
                    label.x1 = 10.0f * b.scale;
                    label.y1 = row_top;
                    label.x2 = gutter - 10.0f * b.scale;
                    label.y2 = row_top + sz.h + 4.0f * b.scale;
                    if (!prim_set_text(&label, TINTA_VEC_AT(char *, sections, t->section)) ||
                        !push_prim(&b, &label))
                        goto done;
                }
            }
        }
    }
    for (i = 0; i < tasks.len; i++) {
        GanttTask *t = TINTA_VEC_PTR(GanttTask, tasks, i);
        float row_top = chart_top + (float)i * row_stride;
        float bar_top = row_top + 2.0f * b.scale;
        float bar_bot = row_top + 26.0f * b.scale - 2.0f * b.scale;
        float x1 = gutter + (float)(t->start - min_day) * day_w;
        float x2 = gutter + (float)(t->finish - min_day) * day_w;
        TintaMermaidExtSize sz;
        TintaMermaidPrim label;
        if (x2 < x1 + 4.0f * b.scale) x2 = x1 + 4.0f * b.scale;
        if (t->milestone) {
            float cx = x1, cy = (bar_top + bar_bot) * 0.5f, r = (bar_bot - bar_top) * 0.5f;
            TintaMermaidExtPoint pts[4] = {
                {cx, cy - r}, {cx + r, cy}, {cx, cy + r}, {cx - r, cy}};
            TintaMermaidPrim diamond = prim_zero();
            diamond.type = TINTA_MERMAID_PRIM_POLYGON;
            diamond.fill = TINTA_MERMAID_ROLE_ACCENT;
            if (!prim_set_pts(&diamond, pts, 4) || !push_prim(&b, &diamond)) goto done;
            sz = measure_text(&b, t->name, &task_style, 0.0f);
            label = prim_zero();
            label.type = TINTA_MERMAID_PRIM_TEXT;
            label.style = task_style;
            label.fill = TINTA_MERMAID_ROLE_TEXT;
            label.align_h = -1;
            label.x1 = cx + r + 6.0f * b.scale;
            label.y1 = bar_top;
            label.x2 = label.x1 + sz.w + 4.0f;
            label.y2 = bar_bot;
            if (!prim_set_text(&label, t->name) || !push_prim(&b, &label)) goto done;
            continue;
        }
        {
            TintaMermaidPrim bar = prim_zero();
            bar.type = TINTA_MERMAID_PRIM_ROUNDRECT;
            bar.radius = 4.0f * b.scale;
            bar.x1 = x1;
            bar.y1 = bar_top;
            bar.x2 = x2;
            bar.y2 = bar_bot;
            if (t->done) {
                bar.fill = TINTA_MERMAID_ROLE_FILL;
                bar.stroke = TINTA_MERMAID_ROLE_MUTED;
            } else if (t->active) {
                bar.fill = TINTA_MERMAID_ROLE_ACCENT_SOFT;
                bar.stroke = TINTA_MERMAID_ROLE_ACCENT;
            } else {
                bar.fill = TINTA_MERMAID_ROLE_SERIES;
                bar.series_index = (int)t->section;
            }
            bar.stroke_width = 1.2f * b.scale;
            if (t->crit) {
                bar.stroke = TINTA_MERMAID_ROLE_CUSTOM;
                bar.custom_r = 0.83f;
                bar.custom_g = 0.28f;
                bar.custom_b = 0.24f;
                bar.stroke_width = 2.0f * b.scale;
            }
            if (!push_prim(&b, &bar)) goto done;
        }
        sz = measure_text(&b, t->name, &task_style, 0.0f);
        label = prim_zero();
        label.type = TINTA_MERMAID_PRIM_TEXT;
        label.style = task_style;
        if (sz.w + 8.0f * b.scale < x2 - x1) {
            label.fill = t->done || t->active ? TINTA_MERMAID_ROLE_TEXT
                                              : TINTA_MERMAID_ROLE_BACKGROUND;
            label.x1 = x1;
            label.y1 = bar_top;
            label.x2 = x2;
            label.y2 = bar_bot;
        } else {
            label.fill = TINTA_MERMAID_ROLE_TEXT;
            label.align_h = -1;
            label.x1 = x2 + 6.0f * b.scale;
            label.y1 = bar_top;
            label.x2 = label.x1 + sz.w + 4.0f;
            label.y2 = bar_bot;
        }
        if (!prim_set_text(&label, t->name) || !push_prim(&b, &label)) goto done;
    }
    built = builder_finish(&b, gutter + chart_w + 90.0f * b.scale, chart_bottom + 24.0f * b.scale);
    free(title);
    free_string_vec(&sections);
    for (i = 0; i < tasks.len; i++) {
        free(TINTA_VEC_AT(GanttTask, tasks, i).name);
        free(TINTA_VEC_AT(GanttTask, tasks, i).id);
    }
    tinta_vec_destroy(&tasks);
    tinta_map_destroy(&task_ids);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free_string_vec(&sections);
    for (i = 0; i < tasks.len; i++) {
        free(TINTA_VEC_AT(GanttTask, tasks, i).name);
        free(TINTA_VEC_AT(GanttTask, tasks, i).id);
    }
    tinta_vec_destroy(&tasks);
    tinta_map_destroy(&task_ids);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static bool view_starts(View value, const char *text) {
    size_t n = strlen(text);
    return value.len >= n && memcmp(value.data, text, n) == 0;
}

static bool view_ends(View value, const char *text) {
    size_t n = strlen(text);
    return value.len >= n && memcmp(value.data + value.len - n, text, n) == 0;
}

static size_t rfind_text(View value, const char *text) {
    size_t n = strlen(text);
    size_t i;
    if (n == 0) return value.len;
    if (n > value.len) return SIZE_MAX;
    for (i = value.len - n + 1; i-- > 0;) {
        if (memcmp(value.data + i, text, n) == 0) return i;
    }
    return SIZE_MAX;
}

static char *concat3(const char *a, const char *b, const char *c) {
    TintaStr8 s;
    if (!tinta_str8_init(&s)) return NULL;
    if (a && !tinta_str8_append(&s, a, strlen(a))) {
        tinta_str8_destroy(&s);
        return NULL;
    }
    if (b && !tinta_str8_append(&s, b, strlen(b))) {
        tinta_str8_destroy(&s);
        return NULL;
    }
    if (c && !tinta_str8_append(&s, c, strlen(c))) {
        tinta_str8_destroy(&s);
        return NULL;
    }
    return s.data;
}

static bool emit_rect(ExtBuilder *b, float x1, float y1, float x2, float y2,
                      TintaMermaidRole fill, TintaMermaidRole stroke, int series,
                      float stroke_width) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_RECT;
    p.x1 = x1;
    p.y1 = y1;
    p.x2 = x2;
    p.y2 = y2;
    p.fill = fill;
    p.stroke = stroke;
    p.series_index = series;
    p.stroke_width = stroke_width;
    return push_prim(b, &p) != NULL;
}

static bool emit_roundrect(ExtBuilder *b, float x1, float y1, float x2, float y2,
                           float radius, TintaMermaidRole fill,
                           TintaMermaidRole stroke, int series, float stroke_width) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_ROUNDRECT;
    p.x1 = x1;
    p.y1 = y1;
    p.x2 = x2;
    p.y2 = y2;
    p.radius = radius;
    p.fill = fill;
    p.stroke = stroke;
    p.series_index = series;
    p.stroke_width = stroke_width;
    return push_prim(b, &p) != NULL;
}

static bool emit_ellipse(ExtBuilder *b, float x1, float y1, float x2, float y2,
                         TintaMermaidRole fill, TintaMermaidRole stroke, int series,
                         float stroke_width) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_ELLIPSE;
    p.x1 = x1;
    p.y1 = y1;
    p.x2 = x2;
    p.y2 = y2;
    p.fill = fill;
    p.stroke = stroke;
    p.series_index = series;
    p.stroke_width = stroke_width;
    return push_prim(b, &p) != NULL;
}

static bool emit_line(ExtBuilder *b, float x1, float y1, float x2, float y2,
                      TintaMermaidRole stroke, int series, float stroke_width,
                      bool dashed, bool arrow, bool open_arrow) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_LINE;
    p.x1 = x1;
    p.y1 = y1;
    p.x2 = x2;
    p.y2 = y2;
    p.stroke = stroke;
    p.series_index = series;
    p.stroke_width = stroke_width;
    p.dashed = dashed;
    p.arrow = arrow;
    p.open_arrow = open_arrow;
    return push_prim(b, &p) != NULL;
}

static bool emit_text_box(ExtBuilder *b, const char *text,
                          const TintaMermaidTextStyle *style, TintaMermaidRole fill,
                          float x1, float y1, float x2, float y2, int align_h,
                          int align_v) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_TEXT;
    p.style = style ? *style : style_make(1.0f, false, false, false);
    p.fill = fill;
    p.x1 = x1;
    p.y1 = y1;
    p.x2 = x2;
    p.y2 = y2;
    p.align_h = align_h;
    p.align_v = align_v;
    if (!prim_set_text(&p, text)) {
        builder_fail(b, "Out of memory");
        return false;
    }
    return push_prim(b, &p) != NULL;
}

static bool emit_poly_pts(ExtBuilder *b, const TintaMermaidExtPoint *pts, size_t n,
                          TintaMermaidRole fill, TintaMermaidRole stroke, int series,
                          float stroke_width) {
    TintaMermaidPrim p = prim_zero();
    p.type = TINTA_MERMAID_PRIM_POLYGON;
    p.fill = fill;
    p.stroke = stroke;
    p.series_index = series;
    p.stroke_width = stroke_width;
    if (!prim_set_pts(&p, pts, n)) {
        builder_fail(b, "Out of memory");
        return false;
    }
    return push_prim(b, &p) != NULL;
}

typedef enum MindShape {
    MIND_PLAIN,
    MIND_ROUNDED,
    MIND_SQUARE,
    MIND_CIRCLE,
    MIND_HEXAGON,
    MIND_CLOUD,
    MIND_BANG
} MindShape;

static MindShape strip_mind_shape(char **text) {
    struct {
        const char *open;
        const char *close;
        MindShape shape;
    } delimiters[] = {
        {"((", "))", MIND_CIRCLE},
        {"))", "((", MIND_BANG},
        {"{{", "}}", MIND_HEXAGON},
        {")", "(", MIND_CLOUD},
        {"(", ")", MIND_ROUNDED},
        {"[", "]", MIND_SQUARE},
    };
    size_t d;
    View value;
    if (!text || !*text) return MIND_PLAIN;
    value = view_text(*text);
    for (d = 0; d < sizeof(delimiters) / sizeof(delimiters[0]); d++) {
        size_t open_len = strlen(delimiters[d].open);
        size_t close_len = strlen(delimiters[d].close);
        size_t open = find_text(value, delimiters[d].open, 0);
        char *inner;
        if (open == SIZE_MAX || !view_ends(value, delimiters[d].close)) continue;
        if (value.len < open + open_len + close_len) continue;
        inner = dup_view(view_substr(value, open + open_len,
                                     value.len - close_len - open - open_len));
        if (!inner) return MIND_PLAIN;
        free(*text);
        *text = inner;
        return delimiters[d].shape;
    }
    return MIND_PLAIN;
}

typedef struct MindNode {
    char *text;
    MindShape shape;
    int indent;
    size_t parent;
    TintaVec children;
    int branch;
    TintaMermaidExtSize text_size;
    float width, height, subtree_height, x, y;
} MindNode;

static void mind_nodes_destroy(TintaVec *nodes) {
    size_t i;
    for (i = 0; i < nodes->len; i++) {
        MindNode *n = TINTA_VEC_PTR(MindNode, *nodes, i);
        free(n->text);
        tinta_vec_destroy(&n->children);
    }
    tinta_vec_destroy(nodes);
}

static TintaMermaidBuilt build_mindmap(const char *source, size_t length,
                                       TintaMermaidMeasureFn measure, void *ctx,
                                       float scale) {
    ExtBuilder b;
    TintaVec indented, nodes, stack, queue;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle root_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle node_style = style_make(0.9f, false, false, false);
    float row_gap, level_gap, max_right = 0.0f, max_bottom = 0.0f;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_indented_lines(source, length, &indented)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&nodes, sizeof(MindNode));
    tinta_vec_init(&stack, sizeof(size_t));
    tinta_vec_init(&queue, sizeof(size_t));
    for (i = 0; i < indented.len; i++) {
        IndentedLine entry = TINTA_VEC_AT(IndentedLine, indented, i);
        View line = entry.text;
        MindNode node;
        size_t index;
        if (!saw_header) {
            if (!starts_with_word(line, "mindmap", NULL)) {
                builder_fail(&b, "Expected mindmap header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (view_starts(line, "::icon")) continue;
        memset(&node, 0, sizeof(node));
        node.text = clean_label(line);
        if (!node.text) {
            builder_fail(&b, "Out of memory");
            goto done;
        }
        node.shape = strip_mind_shape(&node.text);
        node.indent = entry.indent;
        node.parent = SIZE_MAX;
        node.branch = -1;
        tinta_vec_init(&node.children, sizeof(size_t));
        while (stack.len) {
            size_t top = TINTA_VEC_AT(size_t, stack, stack.len - 1);
            if (TINTA_VEC_AT(MindNode, nodes, top).indent < node.indent) break;
            stack.len--;
        }
        if (!stack.len) {
            if (nodes.len) {
                free(node.text);
                tinta_vec_destroy(&node.children);
                builder_fail(&b, "Multiple mindmap roots");
                goto done;
            }
        } else {
            node.parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
        }
        if (!check_item_limit(&b, nodes.len + 1) || !tinta_vec_push(&nodes, &node)) {
            free(node.text);
            tinta_vec_destroy(&node.children);
            builder_fail(&b, nodes.len + 1 > EXT_MAX_ITEMS ? "Too many items"
                                                            : "Out of memory");
            goto done;
        }
        index = nodes.len - 1;
        if (TINTA_VEC_AT(MindNode, nodes, index).parent != SIZE_MAX) {
            size_t parent = TINTA_VEC_AT(MindNode, nodes, index).parent;
            if (!tinta_vec_push(&TINTA_VEC_AT(MindNode, nodes, parent).children,
                                &index)) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
        if (!tinta_vec_push(&stack, &index)) {
            builder_fail(&b, "Out of memory");
            goto done;
        }
    }
    if (!nodes.len) {
        builder_fail(&b, "Empty mindmap");
        goto done;
    }
    {
        MindNode *root = TINTA_VEC_PTR(MindNode, nodes, 0);
        for (i = 0; i < root->children.len; i++) {
            size_t child = TINTA_VEC_AT(size_t, root->children, i);
            TINTA_VEC_AT(MindNode, nodes, child).branch = (int)i;
        }
        for (i = 1; i < nodes.len; i++) {
            MindNode *n = TINTA_VEC_PTR(MindNode, nodes, i);
            if (n->branch < 0 && n->parent != SIZE_MAX)
                n->branch = TINTA_VEC_AT(MindNode, nodes, n->parent).branch;
        }
    }
    for (i = 0; i < nodes.len; i++) {
        MindNode *n = TINTA_VEC_PTR(MindNode, nodes, i);
        const TintaMermaidTextStyle *style = i == 0 ? &root_style : &node_style;
        float pad_x = n->shape == MIND_CIRCLE ? 16.0f : 12.0f;
        float pad_y = n->shape == MIND_CIRCLE ? 12.0f : 6.0f;
        n->text_size = measure_text(&b, n->text, style, 190.0f * b.scale);
        n->width = n->text_size.w + pad_x * 2.0f * b.scale;
        n->height = n->text_size.h + pad_y * 2.0f * b.scale;
    }
    row_gap = 10.0f * b.scale;
    level_gap = 46.0f * b.scale;
    for (i = nodes.len; i-- > 0;) {
        MindNode *n = TINTA_VEC_PTR(MindNode, nodes, i);
        if (!n->children.len) {
            n->subtree_height = n->height;
        } else {
            float total = 0.0f;
            size_t c;
            for (c = 0; c < n->children.len; c++) {
                size_t child = TINTA_VEC_AT(size_t, n->children, c);
                total += TINTA_VEC_AT(MindNode, nodes, child).subtree_height;
            }
            total += row_gap * (float)(n->children.len - 1);
            n->subtree_height = maxf(n->height, total);
        }
    }
    {
        typedef struct PlaceItem {
            size_t node;
            float x, top;
        } PlaceItem;
        TintaVec places;
        PlaceItem first;
        tinta_vec_init(&places, sizeof(PlaceItem));
        first.node = 0;
        first.x = 4.0f * b.scale;
        first.top = 4.0f * b.scale;
        tinta_vec_push(&places, &first);
        while (places.len) {
            PlaceItem item = TINTA_VEC_AT(PlaceItem, places, places.len - 1);
            MindNode *n;
            float child_x, child_top;
            size_t c;
            places.len--;
            n = TINTA_VEC_PTR(MindNode, nodes, item.node);
            n->x = item.x;
            n->y = item.top + (n->subtree_height - n->height) * 0.5f;
            max_right = maxf(max_right, n->x + n->width);
            max_bottom = maxf(max_bottom, item.top + n->subtree_height);
            child_x = item.x + n->width + level_gap;
            child_top = item.top;
            if (n->children.len) {
                float children_h = 0.0f;
                for (c = 0; c < n->children.len; c++) {
                    size_t child = TINTA_VEC_AT(size_t, n->children, c);
                    children_h += TINTA_VEC_AT(MindNode, nodes, child).subtree_height;
                }
                children_h += row_gap * (float)(n->children.len - 1);
                child_top += (n->subtree_height - children_h) * 0.5f;
            }
            for (c = n->children.len; c-- > 0;) {
                PlaceItem next;
                size_t child = TINTA_VEC_AT(size_t, n->children, c);
                float next_top = child_top;
                size_t k;
                for (k = 0; k < c; k++) {
                    size_t earlier = TINTA_VEC_AT(size_t, n->children, k);
                    next_top += TINTA_VEC_AT(MindNode, nodes, earlier).subtree_height +
                                row_gap;
                }
                next.node = child;
                next.x = child_x;
                next.top = next_top;
                tinta_vec_push(&places, &next);
            }
        }
        tinta_vec_destroy(&places);
    }
    for (i = 1; i < nodes.len; i++) {
        const MindNode *n = TINTA_VEC_PTR(MindNode, nodes, i);
        const MindNode *parent = TINTA_VEC_PTR(MindNode, nodes, n->parent);
        float x1 = parent->x + parent->width;
        float y1 = parent->y + parent->height * 0.5f;
        float x2 = n->x;
        float y2 = n->y + n->height * 0.5f;
        float bend = x1 + (x2 - x1) * 0.5f;
        int branch = n->branch > 0 ? n->branch : 0;
        if (n->branch == 0) branch = 0;
        if (!emit_line(&b, x1, y1, bend, y1, TINTA_MERMAID_ROLE_SERIES, branch,
                       2.0f * b.scale, false, false, false))
            goto done;
        if (fabsf(y2 - y1) > 0.5f &&
            !emit_line(&b, bend, y1, bend, y2, TINTA_MERMAID_ROLE_SERIES, branch,
                       2.0f * b.scale, false, false, false))
            goto done;
        if (!emit_line(&b, bend, y2, x2, y2, TINTA_MERMAID_ROLE_SERIES, branch,
                       2.0f * b.scale, false, false, false))
            goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        const MindNode *n = TINTA_VEC_PTR(MindNode, nodes, i);
        int branch = n->branch > 0 ? n->branch : 0;
        bool draw_box = true;
        TintaMermaidPrimType type = TINTA_MERMAID_PRIM_ROUNDRECT;
        float radius = 10.0f * b.scale;
        if (n->branch == 0) branch = 0;
        switch (n->shape) {
            case MIND_CIRCLE:
            case MIND_BANG:
            case MIND_CLOUD:
                type = TINTA_MERMAID_PRIM_ELLIPSE;
                break;
            case MIND_SQUARE:
                type = TINTA_MERMAID_PRIM_RECT;
                break;
            case MIND_PLAIN:
                if (i != 0) draw_box = false;
                break;
            case MIND_ROUNDED:
                radius = (n->height) * 0.5f;
                break;
            case MIND_HEXAGON:
                radius = 8.0f * b.scale;
                break;
            default:
                break;
        }
        if (draw_box) {
            if (type == TINTA_MERMAID_PRIM_ELLIPSE) {
                if (!emit_ellipse(&b, n->x, n->y, n->x + n->width, n->y + n->height,
                                  i == 0 ? TINTA_MERMAID_ROLE_ACCENT
                                         : TINTA_MERMAID_ROLE_SERIES_SOFT,
                                  i == 0 ? TINTA_MERMAID_ROLE_NONE
                                         : TINTA_MERMAID_ROLE_SERIES,
                                  branch, i == 0 ? 0.0f : 1.3f * b.scale))
                    goto done;
            } else if (type == TINTA_MERMAID_PRIM_RECT) {
                if (!emit_rect(&b, n->x, n->y, n->x + n->width, n->y + n->height,
                               TINTA_MERMAID_ROLE_SERIES_SOFT, TINTA_MERMAID_ROLE_SERIES,
                               branch, 1.3f * b.scale))
                    goto done;
            } else if (!emit_roundrect(&b, n->x, n->y, n->x + n->width, n->y + n->height,
                                       radius,
                                       i == 0 ? TINTA_MERMAID_ROLE_ACCENT
                                              : TINTA_MERMAID_ROLE_SERIES_SOFT,
                                       i == 0 ? TINTA_MERMAID_ROLE_NONE
                                              : TINTA_MERMAID_ROLE_SERIES,
                                       branch, i == 0 ? 0.0f : 1.3f * b.scale)) {
                goto done;
            }
        }
        if (!emit_text_box(&b, n->text, i == 0 ? &root_style : &node_style,
                           i == 0 ? TINTA_MERMAID_ROLE_BACKGROUND : TINTA_MERMAID_ROLE_TEXT,
                           n->x, n->y, n->x + n->width, n->y + n->height, 0, 0))
            goto done;
    }
    built = builder_finish(&b, max_right + 8.0f * b.scale, max_bottom + 8.0f * b.scale);
    mind_nodes_destroy(&nodes);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&queue);
    tinta_vec_destroy(&indented);
    return built;
done:
    mind_nodes_destroy(&nodes);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&queue);
    tinta_vec_destroy(&indented);
    return builder_finish(&b, 0, 0);
}
typedef struct TimelinePeriod {
    char *label;
    TintaVec events;
    size_t section;
} TimelinePeriod;

static void timeline_periods_destroy(TintaVec *periods) {
    size_t i;
    for (i = 0; i < periods->len; i++) {
        TimelinePeriod *p = TINTA_VEC_PTR(TimelinePeriod, *periods, i);
        free(p->label);
        free_string_vec(&p->events);
    }
    tinta_vec_destroy(periods);
}

static TintaMermaidBuilt build_timeline(const char *source, size_t length,
                                        TintaMermaidMeasureFn measure, void *ctx,
                                        float scale) {
    ExtBuilder b;
    TintaVec lines, sections, periods;
    char *title = NULL;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle section_style = style_make(0.9f, true, false, false);
    TintaMermaidTextStyle period_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle event_style = style_make(0.85f, false, false, false);
    float max_column, *column_widths = NULL;
    TintaMermaidExtSize *period_sizes = NULL;
    TintaVec event_sizes;
    float column_gap, y, total_width = 0.0f, period_height = 0.0f;
    float period_top, period_bottom, x, max_bottom;
    bool has_sections;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&sections, sizeof(char *));
    tinta_vec_init(&periods, sizeof(TimelinePeriod));
    tinta_vec_init(&event_sizes, sizeof(TintaVec));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "timeline", NULL)) {
                builder_fail(&b, "Expected timeline header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "section", &rest)) {
            char *name = clean_label(rest);
            if (!name || !tinta_vec_push(&sections, &name)) {
                free(name);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        if (line.data[0] == ':') {
            char *event;
            if (!periods.len) {
                builder_fail(&b, "Event before any period");
                goto done;
            }
            event = clean_label(trim_view(view_after(line, 1)));
            if (!event || !tinta_vec_push(&TINTA_VEC_AT(TimelinePeriod, periods,
                                                       periods.len - 1)
                                               .events,
                                          &event)) {
                free(event);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        {
            TimelinePeriod period;
            size_t colon = find_char(line, ':', 0);
            memset(&period, 0, sizeof(period));
            period.section = sections.len ? sections.len - 1 : 0;
            tinta_vec_init(&period.events, sizeof(char *));
            if (colon == SIZE_MAX) {
                period.label = clean_label(line);
            } else {
                View remainder;
                size_t start = 0;
                period.label = clean_label(trim_view(view_substr(line, 0, colon)));
                remainder = view_after(line, colon + 1);
                while (start <= remainder.len) {
                    size_t next = find_char(remainder, ':', start);
                    char *event;
                    if (next == SIZE_MAX) next = remainder.len;
                    event = clean_label(
                        trim_view(view_substr(remainder, start, next - start)));
                    if (event && event[0] && !tinta_vec_push(&period.events, &event)) {
                        free(event);
                        free(period.label);
                        free_string_vec(&period.events);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                    if (!event || !event[0]) free(event);
                    if (next == remainder.len) break;
                    start = next + 1;
                }
            }
            if (!period.label || !check_item_limit(&b, periods.len + 1) ||
                !tinta_vec_push(&periods, &period)) {
                free(period.label);
                free_string_vec(&period.events);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
    }
    if (!periods.len) {
        builder_fail(&b, "No periods");
        goto done;
    }
    if (!sections.len) {
        char *empty = dup_cstr("");
        if (!empty || !tinta_vec_push(&sections, &empty)) {
            free(empty);
            builder_fail(&b, "Out of memory");
            goto done;
        }
    }
    max_column = 150.0f * b.scale;
    column_widths = (float *)calloc(periods.len, sizeof(float));
    period_sizes = (TintaMermaidExtSize *)calloc(periods.len, sizeof(TintaMermaidExtSize));
    if (!column_widths || !period_sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < periods.len; i++) {
        TimelinePeriod *p = TINTA_VEC_PTR(TimelinePeriod, periods, i);
        TintaVec sizes;
        float width;
        size_t e;
        tinta_vec_init(&sizes, sizeof(TintaMermaidExtSize));
        period_sizes[i] = measure_text(&b, p->label, &period_style, max_column);
        width = period_sizes[i].w + 20.0f * b.scale;
        for (e = 0; e < p->events.len; e++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(char *, p->events, e), &event_style,
                             max_column);
            tinta_vec_push(&sizes, &sz);
            width = maxf(width, sz.w + 16.0f * b.scale);
        }
        column_widths[i] = maxf(70.0f * b.scale, width);
        tinta_vec_push(&event_sizes, &sizes);
    }
    column_gap = 10.0f * b.scale;
    y = 4.0f * b.scale;
    for (i = 0; i < periods.len; i++) total_width += column_widths[i] + column_gap;
    total_width -= column_gap;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, y,
                           total_width, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 12.0f * b.scale;
    }
    has_sections = sections.len > 1 ||
                   (TINTA_VEC_AT(char *, sections, 0) &&
                    TINTA_VEC_AT(char *, sections, 0)[0]);
    if (has_sections) {
        float band_h = 24.0f * b.scale;
        float sx = 0.0f;
        size_t start = 0;
        while (start < periods.len) {
            size_t section = TINTA_VEC_AT(TimelinePeriod, periods, start).section;
            size_t end = start;
            float width = 0.0f;
            while (end < periods.len &&
                   TINTA_VEC_AT(TimelinePeriod, periods, end).section == section) {
                width += column_widths[end] + column_gap;
                end++;
            }
            width -= column_gap;
            if (!emit_roundrect(&b, sx, y, sx + width, y + band_h, 5.0f * b.scale,
                                TINTA_MERMAID_ROLE_SERIES_SOFT, TINTA_MERMAID_ROLE_NONE,
                                (int)section, 0.0f))
                goto done;
            if (section < sections.len && TINTA_VEC_AT(char *, sections, section)[0] &&
                !emit_text_box(&b, TINTA_VEC_AT(char *, sections, section),
                               &section_style, TINTA_MERMAID_ROLE_TEXT, sx, y,
                               sx + width, y + band_h, 0, 0))
                goto done;
            sx += width + column_gap;
            start = end;
        }
        y += band_h + 10.0f * b.scale;
    }
    for (i = 0; i < periods.len; i++)
        period_height = maxf(period_height, period_sizes[i].h + 12.0f * b.scale);
    period_top = y;
    period_bottom = y + period_height;
    if (!emit_line(&b, 0, (period_top + period_bottom) * 0.5f, total_width,
                   (period_top + period_bottom) * 0.5f, TINTA_MERMAID_ROLE_MUTED, 0,
                   2.0f * b.scale, false, false, false))
        goto done;
    x = 0.0f;
    max_bottom = period_bottom;
    for (i = 0; i < periods.len; i++) {
        TimelinePeriod *p = TINTA_VEC_PTR(TimelinePeriod, periods, i);
        TintaVec *sizes = TINTA_VEC_PTR(TintaVec, event_sizes, i);
        float event_y = period_bottom + 10.0f * b.scale;
        size_t e;
        if (!emit_roundrect(&b, x, period_top, x + column_widths[i], period_bottom,
                            6.0f * b.scale, TINTA_MERMAID_ROLE_SERIES,
                            TINTA_MERMAID_ROLE_NONE, (int)p->section, 0.0f))
            goto done;
        if (!emit_text_box(&b, p->label, &period_style, TINTA_MERMAID_ROLE_BACKGROUND, x,
                           period_top, x + column_widths[i], period_bottom, 0, 0))
            goto done;
        for (e = 0; e < p->events.len; e++) {
            TintaMermaidExtSize sz = TINTA_VEC_AT(TintaMermaidExtSize, *sizes, e);
            float box_h = sz.h + 10.0f * b.scale;
            float drop_y1 = e == 0 ? period_bottom : event_y - 6.0f * b.scale;
            if (!emit_line(&b, x + column_widths[i] * 0.5f, drop_y1,
                           x + column_widths[i] * 0.5f, event_y, TINTA_MERMAID_ROLE_MUTED,
                           0, 1.0f * b.scale, true, false, false))
                goto done;
            if (!emit_roundrect(&b, x + 2.0f * b.scale, event_y,
                                x + column_widths[i] - 2.0f * b.scale, event_y + box_h,
                                5.0f * b.scale, TINTA_MERMAID_ROLE_SERIES_SOFT,
                                TINTA_MERMAID_ROLE_SERIES, (int)p->section,
                                1.0f * b.scale))
                goto done;
            if (!emit_text_box(&b, TINTA_VEC_AT(char *, p->events, e), &event_style,
                               TINTA_MERMAID_ROLE_TEXT, x + 6.0f * b.scale, event_y,
                               x + column_widths[i] - 6.0f * b.scale, event_y + box_h, 0,
                               0))
                goto done;
            event_y += box_h + 6.0f * b.scale;
        }
        max_bottom = maxf(max_bottom, event_y);
        x += column_widths[i] + column_gap;
    }
    built = builder_finish(&b, total_width, max_bottom + 8.0f * b.scale);
    free(title);
    free(column_widths);
    free(period_sizes);
    for (i = 0; i < event_sizes.len; i++)
        tinta_vec_destroy(TINTA_VEC_PTR(TintaVec, event_sizes, i));
    tinta_vec_destroy(&event_sizes);
    free_string_vec(&sections);
    timeline_periods_destroy(&periods);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free(column_widths);
    free(period_sizes);
    for (i = 0; i < event_sizes.len; i++)
        tinta_vec_destroy(TINTA_VEC_PTR(TintaVec, event_sizes, i));
    tinta_vec_destroy(&event_sizes);
    free_string_vec(&sections);
    timeline_periods_destroy(&periods);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct JourneyTask {
    char *name;
    float score;
    TintaVec actors;
    size_t section;
} JourneyTask;

static void journey_tasks_destroy(TintaVec *tasks) {
    size_t i;
    for (i = 0; i < tasks->len; i++) {
        JourneyTask *t = TINTA_VEC_PTR(JourneyTask, *tasks, i);
        free(t->name);
        free_string_vec(&t->actors);
    }
    tinta_vec_destroy(tasks);
}

static void journey_score_color(float score, float *r, float *g, float *b) {
    float t = (clampf(score, 1.0f, 7.0f) - 1.0f) / 6.0f;
    if (t < 0.5f) {
        float k = t * 2.0f;
        *r = 0.83f + (0.93f - 0.83f) * k;
        *g = 0.28f + (0.69f - 0.28f) * k;
        *b = 0.24f + (0.17f - 0.24f) * k;
    } else {
        float k = (t - 0.5f) * 2.0f;
        *r = 0.93f + (0.30f - 0.93f) * k;
        *g = 0.69f;
        *b = 0.17f + (0.35f - 0.17f) * k;
    }
}

static TintaMermaidBuilt build_journey(const char *source, size_t length,
                                       TintaMermaidMeasureFn measure, void *ctx,
                                       float scale) {
    ExtBuilder b;
    TintaVec lines, sections, tasks;
    char *title = NULL;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle section_style = style_make(0.9f, true, false, false);
    TintaMermaidTextStyle task_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle actor_style = style_make(0.75f, false, false, false);
    TintaMermaidTextStyle score_style = style_make(0.8f, true, false, false);
    float column_width, column_gap, total_width, y;
    float label_height = 0.0f, label_top, lane_height, lane_top, lane_bottom, max_bottom;
    TintaMermaidExtSize *label_sizes = NULL;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&sections, sizeof(char *));
    tinta_vec_init(&tasks, sizeof(JourneyTask));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        size_t first, second;
        JourneyTask task;
        View remainder, score_text, actors;
        size_t pos;
        if (!saw_header) {
            if (!starts_with_word(line, "journey", NULL)) {
                builder_fail(&b, "Expected journey header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "section", &rest)) {
            char *name = clean_label(rest);
            if (!name || !tinta_vec_push(&sections, &name)) {
                free(name);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        first = find_char(line, ':', 0);
        if (first == SIZE_MAX) {
            builder_fail(&b, "Unsupported journey statement");
            goto done;
        }
        memset(&task, 0, sizeof(task));
        tinta_vec_init(&task.actors, sizeof(char *));
        task.name = clean_label(trim_view(view_substr(line, 0, first)));
        task.section = sections.len ? sections.len - 1 : 0;
        remainder = view_after(line, first + 1);
        second = find_char(remainder, ':', 0);
        score_text = second == SIZE_MAX ? remainder : view_substr(remainder, 0, second);
        if (!parse_float(trim_view(score_text), &task.score)) {
            free(task.name);
            free_string_vec(&task.actors);
            builder_fail(&b, "Bad journey score");
            goto done;
        }
        if (second != SIZE_MAX) {
            actors = view_after(remainder, second + 1);
            pos = 0;
            while (pos <= actors.len) {
                size_t comma = find_char(actors, ',', pos);
                View actor_v;
                char *actor;
                if (comma == SIZE_MAX) comma = actors.len;
                actor_v = trim_view(view_substr(actors, pos, comma - pos));
                if (actor_v.len) {
                    actor = dup_view(actor_v);
                    if (!actor || !tinta_vec_push(&task.actors, &actor)) {
                        free(actor);
                        free(task.name);
                        free_string_vec(&task.actors);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                }
                if (comma == actors.len) break;
                pos = comma + 1;
            }
        }
        if (!task.name || !check_item_limit(&b, tasks.len + 1) ||
            !tinta_vec_push(&tasks, &task)) {
            free(task.name);
            free_string_vec(&task.actors);
            builder_fail(&b, "Out of memory");
            goto done;
        }
    }
    if (!tasks.len) {
        builder_fail(&b, "No tasks");
        goto done;
    }
    if (!sections.len) {
        char *empty = dup_cstr("");
        if (!empty || !tinta_vec_push(&sections, &empty)) {
            free(empty);
            builder_fail(&b, "Out of memory");
            goto done;
        }
    }
    column_width = 96.0f * b.scale;
    column_gap = 8.0f * b.scale;
    total_width = (float)tasks.len * (column_width + column_gap) - column_gap;
    y = 4.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, y,
                           total_width, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 12.0f * b.scale;
    }
    if (sections.len > 1 || TINTA_VEC_AT(char *, sections, 0)[0]) {
        float band_h = 24.0f * b.scale;
        size_t start = 0;
        float sx = 0.0f;
        while (start < tasks.len) {
            size_t section = TINTA_VEC_AT(JourneyTask, tasks, start).section;
            size_t end = start;
            float width = 0.0f;
            while (end < tasks.len &&
                   TINTA_VEC_AT(JourneyTask, tasks, end).section == section) {
                width += column_width + column_gap;
                end++;
            }
            width -= column_gap;
            if (!emit_roundrect(&b, sx, y, sx + width, y + band_h, 5.0f * b.scale,
                                TINTA_MERMAID_ROLE_SERIES_SOFT, TINTA_MERMAID_ROLE_NONE,
                                (int)section, 0.0f))
                goto done;
            if (section < sections.len && TINTA_VEC_AT(char *, sections, section)[0] &&
                !emit_text_box(&b, TINTA_VEC_AT(char *, sections, section),
                               &section_style, TINTA_MERMAID_ROLE_TEXT, sx, y,
                               sx + width, y + band_h, 0, 0))
                goto done;
            sx += width + column_gap;
            start = end;
        }
        y += band_h + 10.0f * b.scale;
    }
    label_sizes = (TintaMermaidExtSize *)calloc(tasks.len, sizeof(TintaMermaidExtSize));
    if (!label_sizes) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < tasks.len; i++) {
        label_sizes[i] =
            measure_text(&b, TINTA_VEC_AT(JourneyTask, tasks, i).name, &task_style,
                         column_width - 8.0f * b.scale);
        label_height = maxf(label_height, label_sizes[i].h);
    }
    label_top = y;
    y += label_height + 10.0f * b.scale;
    lane_height = 110.0f * b.scale;
    lane_top = y;
    lane_bottom = y + lane_height;
    (void)lane_top;
    for (i = 0; i + 1 < tasks.len; i++) {
        float s0 = TINTA_VEC_AT(JourneyTask, tasks, i).score;
        float s1 = TINTA_VEC_AT(JourneyTask, tasks, i + 1).score;
        float y0 = lane_bottom - (clampf(s0, 1.0f, 7.0f) - 1.0f) / 6.0f *
                                     (lane_height - 18.0f * b.scale) -
                   9.0f * b.scale;
        float y1 = lane_bottom - (clampf(s1, 1.0f, 7.0f) - 1.0f) / 6.0f *
                                     (lane_height - 18.0f * b.scale) -
                   9.0f * b.scale;
        if (!emit_line(&b, ((float)i + 0.5f) * (column_width + column_gap), y0,
                       ((float)i + 1.5f) * (column_width + column_gap), y1,
                       TINTA_MERMAID_ROLE_MUTED, 0, 1.4f * b.scale, false, false, false))
            goto done;
    }
    max_bottom = lane_bottom;
    for (i = 0; i < tasks.len; i++) {
        JourneyTask *t = TINTA_VEC_PTR(JourneyTask, tasks, i);
        float x = (float)i * (column_width + column_gap);
        float cx = x + column_width * 0.5f;
        float clamped = clampf(t->score, 1.0f, 7.0f);
        float dot_y = lane_bottom - (clamped - 1.0f) / 6.0f * (lane_height - 18.0f * b.scale) -
                      9.0f * b.scale;
        float radius = 11.0f * b.scale;
        TintaMermaidPrim dot = prim_zero();
        char buffer[8];
        if (!emit_text_box(&b, t->name, &task_style, TINTA_MERMAID_ROLE_TEXT,
                           x + 4.0f * b.scale, label_top, x + column_width - 4.0f * b.scale,
                           label_top + label_height, 0, 0))
            goto done;
        dot.type = TINTA_MERMAID_PRIM_ELLIPSE;
        dot.x1 = cx - radius;
        dot.y1 = dot_y - radius;
        dot.x2 = cx + radius;
        dot.y2 = dot_y + radius;
        dot.fill = TINTA_MERMAID_ROLE_CUSTOM;
        journey_score_color(t->score, &dot.custom_r, &dot.custom_g, &dot.custom_b);
        if (!push_prim(&b, &dot)) goto done;
        snprintf(buffer, sizeof(buffer), "%d", (int)floorf(t->score + 0.5f));
        if (!emit_text_box(&b, buffer, &score_style, TINTA_MERMAID_ROLE_BACKGROUND,
                           cx - radius, dot_y - radius, cx + radius, dot_y + radius, 0, 0))
            goto done;
        if (t->actors.len) {
            char *joined = join_strings((const char *const *)t->actors.data, t->actors.len,
                                        ", ");
            TintaMermaidExtSize sz;
            if (!joined) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            sz = measure_text(&b, joined, &actor_style, column_width - 4.0f * b.scale);
            if (!emit_text_box(&b, joined, &actor_style, TINTA_MERMAID_ROLE_MUTED,
                               x + 2.0f * b.scale, lane_bottom + 4.0f * b.scale,
                               x + column_width - 2.0f * b.scale,
                               lane_bottom + 4.0f * b.scale + sz.h, 0, 0)) {
                free(joined);
                goto done;
            }
            max_bottom = maxf(max_bottom, lane_bottom + 4.0f * b.scale + sz.h);
            free(joined);
        }
    }
    built = builder_finish(&b, total_width, max_bottom + 8.0f * b.scale);
    free(title);
    free(label_sizes);
    free_string_vec(&sections);
    journey_tasks_destroy(&tasks);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free(label_sizes);
    free_string_vec(&sections);
    journey_tasks_destroy(&tasks);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}
static void parse_axis_labels(View rest, char **low, char **high) {
    size_t arrow = find_text(rest, "-->", 0);
    free(*low);
    free(*high);
    if (arrow == SIZE_MAX) {
        *low = unquote_view(rest);
        *high = dup_cstr("");
    } else {
        *low = unquote_view(trim_view(view_substr(rest, 0, arrow)));
        *high = unquote_view(trim_view(view_after(rest, arrow + 3)));
    }
}

typedef struct QuadrantPoint {
    char *name;
    float x, y;
} QuadrantPoint;

static TintaMermaidBuilt build_quadrant(const char *source, size_t length,
                                        TintaMermaidMeasureFn measure, void *ctx,
                                        float scale) {
    ExtBuilder b;
    TintaVec lines, points;
    char *title = NULL, *x_low = NULL, *x_high = NULL, *y_low = NULL, *y_high = NULL;
    char *quadrants[4] = {NULL, NULL, NULL, NULL};
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle quadrant_style = style_make(0.95f, true, false, false);
    TintaMermaidTextStyle axis_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle point_style = style_make(0.8f, false, false, false);
    float plot_size, left_gutter, axis_band, y, plot_left, plot_top, plot_bottom;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&points, sizeof(QuadrantPoint));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        int q;
        bool is_q = false;
        if (!saw_header) {
            if (!starts_with_word(line, "quadrantChart", NULL)) {
                builder_fail(&b, "Expected quadrantChart header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "x-axis", &rest)) {
            parse_axis_labels(rest, &x_low, &x_high);
            continue;
        }
        if (starts_with_word(line, "y-axis", &rest)) {
            parse_axis_labels(rest, &y_low, &y_high);
            continue;
        }
        for (q = 0; q < 4; q++) {
            char keyword[16];
            snprintf(keyword, sizeof(keyword), "quadrant-%d", q + 1);
            if (starts_with_word(line, keyword, &rest)) {
                free(quadrants[q]);
                quadrants[q] = clean_label(rest);
                is_q = true;
                break;
            }
        }
        if (is_q) continue;
        {
            size_t colon = find_char(line, ':', 0);
            TintaVec pair;
            if (colon != SIZE_MAX) {
                tinta_vec_init(&pair, sizeof(char *));
                if (parse_bracket_list(trim_view(view_after(line, colon + 1)), &pair) &&
                    pair.len == 2) {
                    QuadrantPoint pt;
                    float px = 0.0f, py = 0.0f;
                    pt.name = clean_label(trim_view(view_substr(line, 0, colon)));
                    if (pt.name &&
                        parse_float(view_text(TINTA_VEC_AT(char *, pair, 0)), &px) &&
                        parse_float(view_text(TINTA_VEC_AT(char *, pair, 1)), &py) &&
                        check_item_limit(&b, points.len + 1) &&
                        tinta_vec_push(&points, &pt)) {
                        TINTA_VEC_AT(QuadrantPoint, points, points.len - 1).x = px;
                        TINTA_VEC_AT(QuadrantPoint, points, points.len - 1).y = py;
                        free_string_vec(&pair);
                        continue;
                    }
                    free(pt.name);
                }
                free_string_vec(&pair);
            }
        }
        builder_fail(&b, "Unsupported quadrant statement");
        goto done;
    }
    plot_size = 380.0f * b.scale;
    left_gutter = 8.0f * b.scale;
    axis_band = 22.0f * b.scale;
    y = 4.0f * b.scale;
    plot_left = left_gutter + axis_band;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, plot_left, y,
                           plot_left + plot_size, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 10.0f * b.scale;
    }
    plot_top = y;
    {
        float ox[4] = {plot_left + plot_size * 0.5f, plot_left, plot_left,
                       plot_left + plot_size * 0.5f};
        float oy[4] = {plot_top, plot_top, plot_top + plot_size * 0.5f,
                       plot_top + plot_size * 0.5f};
        int q;
        for (q = 0; q < 4; q++) {
            if (!emit_rect(&b, ox[q], oy[q], ox[q] + plot_size * 0.5f,
                           oy[q] + plot_size * 0.5f, TINTA_MERMAID_ROLE_SERIES_SOFT,
                           TINTA_MERMAID_ROLE_NONE, q, 0.0f))
                goto done;
            if (quadrants[q] && quadrants[q][0] &&
                !emit_text_box(&b, quadrants[q], &quadrant_style, TINTA_MERMAID_ROLE_MUTED,
                               ox[q] + 6.0f * b.scale, oy[q] + 6.0f * b.scale,
                               ox[q] + plot_size * 0.5f - 6.0f * b.scale,
                               oy[q] + plot_size * 0.5f - 6.0f * b.scale, 0, 0))
                goto done;
        }
    }
    if (!emit_rect(&b, plot_left, plot_top, plot_left + plot_size, plot_top + plot_size,
                   TINTA_MERMAID_ROLE_NONE, TINTA_MERMAID_ROLE_MUTED, 0, 1.2f * b.scale))
        goto done;
    if (!emit_line(&b, plot_left + plot_size * 0.5f, plot_top, plot_left + plot_size * 0.5f,
                   plot_top + plot_size, TINTA_MERMAID_ROLE_MUTED, 0, 0.8f * b.scale, false,
                   false, false) ||
        !emit_line(&b, plot_left, plot_top + plot_size * 0.5f, plot_left + plot_size,
                   plot_top + plot_size * 0.5f, TINTA_MERMAID_ROLE_MUTED, 0,
                   0.8f * b.scale, false, false, false))
        goto done;
    for (i = 0; i < points.len; i++) {
        QuadrantPoint *pt = TINTA_VEC_PTR(QuadrantPoint, points, i);
        float px = plot_left + pt->x * plot_size;
        float py = plot_top + (1.0f - pt->y) * plot_size;
        float radius = 5.0f * b.scale;
        TintaMermaidExtSize sz = measure_text(&b, pt->name, &point_style, 0.0f);
        if (!emit_ellipse(&b, px - radius, py - radius, px + radius, py + radius,
                          TINTA_MERMAID_ROLE_ACCENT, TINTA_MERMAID_ROLE_NONE, 0, 0.0f))
            goto done;
        if (!emit_text_box(&b, pt->name, &point_style, TINTA_MERMAID_ROLE_TEXT,
                           px - sz.w * 0.5f - 2.0f, py - radius - sz.h - 2.0f * b.scale,
                           px + sz.w * 0.5f + 2.0f, py - radius - 2.0f * b.scale, 0, 0))
            goto done;
    }
    plot_bottom = plot_top + plot_size;
    if (x_low && x_low[0]) {
        TintaMermaidExtSize sz = measure_text(&b, x_low, &axis_style, 0.0f);
        if (!emit_text_box(&b, x_low, &axis_style, TINTA_MERMAID_ROLE_MUTED, plot_left,
                           plot_bottom + 6.0f * b.scale, plot_left + plot_size * 0.5f,
                           plot_bottom + 6.0f * b.scale + sz.h, -1, 0))
            goto done;
    }
    if (x_high && x_high[0]) {
        TintaMermaidExtSize sz = measure_text(&b, x_high, &axis_style, 0.0f);
        if (!emit_text_box(&b, x_high, &axis_style, TINTA_MERMAID_ROLE_MUTED,
                           plot_left + plot_size * 0.5f, plot_bottom + 6.0f * b.scale,
                           plot_left + plot_size, plot_bottom + 6.0f * b.scale + sz.h, 1,
                           0))
            goto done;
    }
    if ((y_high && y_high[0]) || (y_low && y_low[0])) {
        TintaMermaidExtSize low_sz = measure_text(&b, y_low ? y_low : "", &axis_style, 0.0f);
        TintaMermaidExtSize high_sz =
            measure_text(&b, y_high ? y_high : "", &axis_style, 0.0f);
        float axis_width = maxf(low_sz.w, high_sz.w);
        if (y_high && y_high[0] &&
            !emit_text_box(&b, y_high, &axis_style, TINTA_MERMAID_ROLE_MUTED,
                           plot_left - axis_width - 10.0f * b.scale, plot_top,
                           plot_left - 10.0f * b.scale, plot_top + high_sz.h, 1, 0))
            goto done;
        if (y_low && y_low[0] &&
            !emit_text_box(&b, y_low, &axis_style, TINTA_MERMAID_ROLE_MUTED,
                           plot_left - axis_width - 10.0f * b.scale, plot_bottom - low_sz.h,
                           plot_left - 10.0f * b.scale, plot_bottom, 1, 0))
            goto done;
    }
    built = builder_finish(&b, plot_left + plot_size + 8.0f * b.scale,
                           plot_bottom + 26.0f * b.scale);
    normalize_left(&built);
    free(title);
    free(x_low);
    free(x_high);
    free(y_low);
    free(y_high);
    for (i = 0; i < 4; i++) free(quadrants[i]);
    for (i = 0; i < points.len; i++) free(TINTA_VEC_AT(QuadrantPoint, points, i).name);
    tinta_vec_destroy(&points);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free(x_low);
    free(x_high);
    free(y_low);
    free(y_high);
    for (i = 0; i < 4; i++) free(quadrants[i]);
    for (i = 0; i < points.len; i++) free(TINTA_VEC_AT(QuadrantPoint, points, i).name);
    tinta_vec_destroy(&points);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct XySeries {
    bool is_line;
    TintaVec values;
} XySeries;

static void xy_series_destroy(TintaVec *series) {
    size_t i;
    for (i = 0; i < series->len; i++)
        tinta_vec_destroy(&TINTA_VEC_AT(XySeries, *series, i).values);
    tinta_vec_destroy(series);
}

static char *format_xy_value(float value) {
    char buffer[32];
    if (fabsf(value - floorf(value + 0.5f)) < 0.001f && fabsf(value) < 1e7f)
        snprintf(buffer, sizeof(buffer), "%d", (int)floorf(value + 0.5f));
    else
        snprintf(buffer, sizeof(buffer), "%.4g", value);
    return dup_cstr(buffer);
}

static TintaMermaidBuilt build_xy(const char *source, size_t length,
                                  TintaMermaidMeasureFn measure, void *ctx, float scale) {
    ExtBuilder b;
    TintaVec lines, categories, series;
    char *title = NULL, *x_title = NULL, *y_title = NULL;
    float y_min = 0.0f, y_max = 0.0f;
    bool y_range_set = false, saw_header = false;
    size_t i, category_count = 0, bar_series_count = 0, bar_index = 0;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle axis_style = style_make(0.75f, false, false, false);
    TintaMermaidTextStyle axis_title_style = style_make(0.85f, false, false, false);
    float range, rough_step, magnitude, normalized, step, tick_start, y_gutter = 0.0f;
    float plot_width, plot_height, y, plot_left, plot_top, plot_bottom, category_width;
    float label_bottom;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&categories, sizeof(char *));
    tinta_vec_init(&series, sizeof(XySeries));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        bool is_bar, is_line;
        if (!saw_header) {
            if (!starts_with_word(line, "xychart-beta", &rest) &&
                !starts_with_word(line, "xychart", &rest)) {
                builder_fail(&b, "Expected xychart header");
                goto done;
            }
            if (trim_view(rest).len) {
                builder_fail(&b, "Horizontal xy charts are not supported");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = unquote_view(rest);
            continue;
        }
        if (starts_with_word(line, "x-axis", &rest)) {
            View remainder = trim_view(rest);
            if (remainder.len && remainder.data[0] == '"') {
                size_t close = find_char(remainder, '"', 1);
                if (close != SIZE_MAX) {
                    free(x_title);
                    x_title = dup_view(view_substr(remainder, 1, close - 1));
                    remainder = trim_view(view_after(remainder, close + 1));
                }
            }
            if (remainder.len) {
                if (!parse_bracket_list(remainder, &categories)) {
                    size_t arrow = find_text(remainder, "-->", 0);
                    char *a, *c;
                    if (arrow == SIZE_MAX) {
                        builder_fail(&b, "Bad x-axis");
                        goto done;
                    }
                    a = unquote_view(trim_view(view_substr(remainder, 0, arrow)));
                    c = unquote_view(trim_view(view_after(remainder, arrow + 3)));
                    if (!a || !c || !tinta_vec_push(&categories, &a) ||
                        !tinta_vec_push(&categories, &c)) {
                        free(a);
                        free(c);
                        builder_fail(&b, "Out of memory");
                        goto done;
                    }
                }
            }
            continue;
        }
        if (starts_with_word(line, "y-axis", &rest)) {
            View remainder = trim_view(rest);
            size_t arrow;
            if (remainder.len && remainder.data[0] == '"') {
                size_t close = find_char(remainder, '"', 1);
                if (close != SIZE_MAX) {
                    free(y_title);
                    y_title = dup_view(view_substr(remainder, 1, close - 1));
                    remainder = trim_view(view_after(remainder, close + 1));
                }
            }
            arrow = find_text(remainder, "-->", 0);
            if (arrow != SIZE_MAX &&
                parse_float(view_substr(remainder, 0, arrow), &y_min) &&
                parse_float(view_after(remainder, arrow + 3), &y_max))
                y_range_set = true;
            continue;
        }
        is_bar = starts_with_word(line, "bar", &rest);
        is_line = !is_bar && starts_with_word(line, "line", &rest);
        if (is_bar || is_line) {
            View remainder = trim_view(rest);
            TintaVec raw;
            XySeries one;
            size_t v;
            if (remainder.len && remainder.data[0] == '"') {
                size_t close = find_char(remainder, '"', 1);
                if (close != SIZE_MAX) remainder = trim_view(view_after(remainder, close + 1));
            }
            tinta_vec_init(&raw, sizeof(char *));
            if (!parse_bracket_list(remainder, &raw)) {
                free_string_vec(&raw);
                builder_fail(&b, "Bad series data");
                goto done;
            }
            memset(&one, 0, sizeof(one));
            one.is_line = is_line;
            tinta_vec_init(&one.values, sizeof(float));
            for (v = 0; v < raw.len; v++) {
                float number = 0.0f;
                if (!parse_float(view_text(TINTA_VEC_AT(char *, raw, v)), &number)) {
                    tinta_vec_destroy(&one.values);
                    free_string_vec(&raw);
                    builder_fail(&b, "Bad series value");
                    goto done;
                }
                tinta_vec_push(&one.values, &number);
            }
            free_string_vec(&raw);
            if (!check_item_limit(&b, series.len + 1) || !tinta_vec_push(&series, &one)) {
                tinta_vec_destroy(&one.values);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        builder_fail(&b, "Unsupported xychart statement");
        goto done;
    }
    if (!series.len) {
        builder_fail(&b, "No series");
        goto done;
    }
    for (i = 0; i < series.len; i++)
        if (TINTA_VEC_AT(XySeries, series, i).values.len > category_count)
            category_count = TINTA_VEC_AT(XySeries, series, i).values.len;
    while (categories.len < category_count) {
        char buf[16];
        char *label;
        snprintf(buf, sizeof(buf), "%d", (int)categories.len + 1);
        label = dup_cstr(buf);
        if (!label || !tinta_vec_push(&categories, &label)) {
            free(label);
            builder_fail(&b, "Out of memory");
            goto done;
        }
    }
    if (!y_range_set) {
        XySeries *first = TINTA_VEC_PTR(XySeries, series, 0);
        y_min = first->values.len ? TINTA_VEC_AT(float, first->values, 0) : 0.0f;
        y_max = y_min;
        for (i = 0; i < series.len; i++) {
            size_t v;
            TintaVec *vals = &TINTA_VEC_AT(XySeries, series, i).values;
            for (v = 0; v < vals->len; v++) {
                float value = TINTA_VEC_AT(float, *vals, v);
                y_min = minf(y_min, value);
                y_max = maxf(y_max, value);
            }
        }
        if (y_min > 0.0f) y_min = 0.0f;
        if (y_max == y_min) y_max = y_min + 1.0f;
    }
    range = y_max - y_min;
    rough_step = range / 5.0f;
    magnitude = powf(10.0f, floorf(log10f(rough_step > 0.0f ? rough_step : 1.0f)));
    normalized = rough_step / magnitude;
    step = magnitude * (normalized <= 1.0f   ? 1.0f
                        : normalized <= 2.0f ? 2.0f
                        : normalized <= 5.0f ? 5.0f
                                             : 10.0f);
    tick_start = ceilf(y_min / step) * step;
    {
        float tick;
        for (tick = tick_start; tick <= y_max + step * 0.01f; tick += step) {
            char *label = format_xy_value(tick);
            if (label) {
                y_gutter = maxf(y_gutter, measure_text(&b, label, &axis_style, 0.0f).w);
                free(label);
            }
        }
    }
    y_gutter += 12.0f * b.scale;
    plot_width = maxf(340.0f, minf(640.0f, (float)category_count * 90.0f)) * b.scale;
    plot_height = 280.0f * b.scale;
    y = 4.0f * b.scale;
    plot_left = y_gutter;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, plot_left, y,
                           plot_left + plot_width, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 8.0f * b.scale;
    }
    if (y_title && y_title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, y_title, &axis_title_style, 0.0f);
        if (!emit_text_box(&b, y_title, &axis_title_style, TINTA_MERMAID_ROLE_MUTED, 2.0f, y,
                           2.0f + sz.w + 4.0f, y + sz.h, -1, 0))
            goto done;
        y += sz.h + 6.0f * b.scale;
    }
    plot_top = y;
    plot_bottom = plot_top + plot_height;
    {
        float tick;
        for (tick = tick_start; tick <= y_max + step * 0.01f; tick += step) {
            float gy = plot_bottom - (tick - y_min) / (y_max - y_min) * plot_height;
            char *label = format_xy_value(tick);
            TintaMermaidExtSize sz;
            if (!emit_line(&b, plot_left, gy, plot_left + plot_width, gy,
                           TINTA_MERMAID_ROLE_MUTED, 0, 0.5f * b.scale, false, false, false)) {
                free(label);
                goto done;
            }
            if (!label) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            sz = measure_text(&b, label, &axis_style, 0.0f);
            if (!emit_text_box(&b, label, &axis_style, TINTA_MERMAID_ROLE_MUTED,
                               plot_left - sz.w - 8.0f * b.scale, gy - sz.h * 0.5f,
                               plot_left - 6.0f * b.scale, gy + sz.h * 0.5f, 1, 0)) {
                free(label);
                goto done;
            }
            free(label);
        }
    }
    if (!emit_line(&b, plot_left, plot_bottom, plot_left + plot_width, plot_bottom,
                   TINTA_MERMAID_ROLE_MUTED, 0, 1.2f * b.scale, false, false, false) ||
        !emit_line(&b, plot_left, plot_top, plot_left, plot_bottom, TINTA_MERMAID_ROLE_MUTED,
                   0, 1.2f * b.scale, false, false, false))
        goto done;
    category_width = plot_width / (float)category_count;
    for (i = 0; i < series.len; i++)
        if (!TINTA_VEC_AT(XySeries, series, i).is_line) bar_series_count++;
    for (i = 0; i < series.len; i++) {
        XySeries *one = TINTA_VEC_PTR(XySeries, series, i);
        float group_width, bar_width;
        size_t v;
        if (one->is_line) continue;
        group_width = category_width * 0.62f;
        bar_width = group_width / (float)(bar_series_count ? bar_series_count : 1);
        for (v = 0; v < one->values.len; v++) {
            float cx = plot_left + ((float)v + 0.5f) * category_width;
            float x1 = cx - group_width * 0.5f + (float)bar_index * bar_width;
            float y1 = plot_bottom - (TINTA_VEC_AT(float, one->values, v) - y_min) /
                                         (y_max - y_min) * plot_height;
            float y2 = plot_bottom - (maxf(y_min, 0.0f) - y_min) / (y_max - y_min) * plot_height;
            if (y2 < y1) {
                float tmp = y1;
                y1 = y2;
                y2 = tmp;
            }
            if (!emit_rect(&b, x1 + 1.0f * b.scale, y1, x1 + bar_width - 1.0f * b.scale, y2,
                           TINTA_MERMAID_ROLE_SERIES, TINTA_MERMAID_ROLE_NONE, (int)i, 0.0f))
                goto done;
        }
        bar_index++;
    }
    for (i = 0; i < series.len; i++) {
        XySeries *one = TINTA_VEC_PTR(XySeries, series, i);
        size_t v;
        if (!one->is_line) continue;
        for (v = 0; v + 1 < one->values.len; v++) {
            float x1 = plot_left + ((float)v + 0.5f) * category_width;
            float y1 = plot_bottom - (TINTA_VEC_AT(float, one->values, v) - y_min) /
                                         (y_max - y_min) * plot_height;
            float x2 = plot_left + ((float)v + 1.5f) * category_width;
            float y2 = plot_bottom - (TINTA_VEC_AT(float, one->values, v + 1) - y_min) /
                                         (y_max - y_min) * plot_height;
            if (!emit_line(&b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_SERIES, (int)i,
                           2.2f * b.scale, false, false, false))
                goto done;
        }
        for (v = 0; v < one->values.len; v++) {
            float radius = 3.5f * b.scale;
            float cx = plot_left + ((float)v + 0.5f) * category_width;
            float cy = plot_bottom - (TINTA_VEC_AT(float, one->values, v) - y_min) /
                                         (y_max - y_min) * plot_height;
            if (!emit_ellipse(&b, cx - radius, cy - radius, cx + radius, cy + radius,
                              TINTA_MERMAID_ROLE_SERIES, TINTA_MERMAID_ROLE_NONE, (int)i,
                              0.0f))
                goto done;
        }
    }
    label_bottom = plot_bottom;
    for (i = 0; i < category_count; i++) {
        TintaMermaidExtSize sz =
            measure_text(&b, TINTA_VEC_AT(char *, categories, i), &axis_style,
                         category_width - 6.0f * b.scale);
        if (!emit_text_box(&b, TINTA_VEC_AT(char *, categories, i), &axis_style,
                           TINTA_MERMAID_ROLE_MUTED,
                           plot_left + (float)i * category_width + 3.0f * b.scale,
                           plot_bottom + 5.0f * b.scale,
                           plot_left + ((float)i + 1.0f) * category_width - 3.0f * b.scale,
                           plot_bottom + 5.0f * b.scale + sz.h, 0, 0))
            goto done;
        label_bottom = maxf(label_bottom, plot_bottom + 5.0f * b.scale + sz.h);
    }
    if (x_title && x_title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, x_title, &axis_title_style, 0.0f);
        if (!emit_text_box(&b, x_title, &axis_title_style, TINTA_MERMAID_ROLE_MUTED, plot_left,
                           label_bottom + 4.0f * b.scale, plot_left + plot_width,
                           label_bottom + 4.0f * b.scale + sz.h, 0, 0))
            goto done;
        label_bottom += 4.0f * b.scale + sz.h;
    }
    built = builder_finish(&b, plot_left + plot_width + 8.0f * b.scale,
                           label_bottom + 8.0f * b.scale);
    free(title);
    free(x_title);
    free(y_title);
    free_string_vec(&categories);
    xy_series_destroy(&series);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free(x_title);
    free(y_title);
    free_string_vec(&categories);
    xy_series_destroy(&series);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct PacketField {
    int start, end;
    char *label;
} PacketField;

static TintaMermaidBuilt build_packet(const char *source, size_t length,
                                      TintaMermaidMeasureFn measure, void *ctx,
                                      float scale) {
    ExtBuilder b;
    TintaVec lines, fields;
    char *title = NULL;
    int next_bit = 0;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle label_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle bit_style = style_make(0.68f, false, false, false);
    float cell_width, row_height, diagram_width, y, grid_top;
    int row_count;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&fields, sizeof(PacketField));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest, range;
        size_t colon, dash;
        PacketField field;
        if (!saw_header) {
            if (!starts_with_word(line, "packet-beta", NULL) &&
                !starts_with_word(line, "packet", NULL)) {
                builder_fail(&b, "Expected packet header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        colon = find_char(line, ':', 0);
        if (colon == SIZE_MAX) {
            builder_fail(&b, "Expected bits: label");
            goto done;
        }
        range = trim_view(view_substr(line, 0, colon));
        memset(&field, 0, sizeof(field));
        if (range.len && range.data[0] == '+') {
            int count = 0;
            if (!parse_int(view_after(range, 1), &count) || count <= 0) {
                builder_fail(&b, "Bad packet bit range");
                goto done;
            }
            field.start = next_bit;
            field.end = next_bit + count - 1;
        } else {
            dash = find_char(range, '-', 0);
            if (dash == SIZE_MAX) {
                if (!parse_int(range, &field.start)) {
                    builder_fail(&b, "Bad packet bit range");
                    goto done;
                }
                field.end = field.start;
            } else if (!parse_int(view_substr(range, 0, dash), &field.start) ||
                       !parse_int(view_after(range, dash + 1), &field.end)) {
                builder_fail(&b, "Bad packet bit range");
                goto done;
            }
        }
        if (field.start != next_bit || field.end < field.start) {
            builder_fail(&b, "Packet fields must be contiguous");
            goto done;
        }
        field.label = read_label(view_after(line, colon + 1));
        if (!field.label || !check_item_limit(&b, fields.len + 1) ||
            !tinta_vec_push(&fields, &field)) {
            free(field.label);
            builder_fail(&b, "Out of memory");
            goto done;
        }
        next_bit = field.end + 1;
    }
    if (!fields.len) {
        builder_fail(&b, "No packet fields");
        goto done;
    }
    cell_width = 24.0f * b.scale;
    row_height = 44.0f * b.scale;
    diagram_width = 32.0f * cell_width;
    y = 4.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, y,
                           diagram_width, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 10.0f * b.scale;
    }
    grid_top = y;
    for (i = 0; i < fields.len; i++) {
        PacketField *field = TINTA_VEC_PTR(PacketField, fields, i);
        int bit = field->start;
        while (bit <= field->end) {
            int row = bit / 32;
            int row_end = field->end < (row + 1) * 32 - 1 ? field->end : (row + 1) * 32 - 1;
            int col0 = bit % 32;
            int col1 = row_end % 32;
            float x1 = (float)col0 * cell_width;
            float y1 = grid_top + (float)row * row_height;
            float x2 = (float)(col1 + 1) * cell_width;
            float y2 = y1 + row_height;
            float inset = 3.0f * b.scale;
            float bit_row_h = 12.0f * b.scale;
            char start_buf[16], end_buf[16];
            if (!emit_rect(&b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_FILL,
                           TINTA_MERMAID_ROLE_STROKE, 0, 1.2f * b.scale))
                goto done;
            snprintf(start_buf, sizeof(start_buf), "%d", bit);
            if (row_end > bit) {
                snprintf(end_buf, sizeof(end_buf), "%d", row_end);
                if (!emit_text_box(&b, start_buf, &bit_style, TINTA_MERMAID_ROLE_MUTED,
                                   x1 + inset, y1 + inset, x2 - inset, y1 + inset + bit_row_h,
                                   -1, -1) ||
                    !emit_text_box(&b, end_buf, &bit_style, TINTA_MERMAID_ROLE_MUTED,
                                   x1 + inset, y1 + inset, x2 - inset, y1 + inset + bit_row_h,
                                   1, -1))
                    goto done;
            } else if (!emit_text_box(&b, start_buf, &bit_style, TINTA_MERMAID_ROLE_MUTED,
                                      x1 + inset, y1 + inset, x2 - inset,
                                      y1 + inset + bit_row_h, 0, -1)) {
                goto done;
            }
            if (!emit_text_box(&b, field->label, &label_style, TINTA_MERMAID_ROLE_TEXT,
                               x1 + inset, y1 + bit_row_h, x2 - inset, y2 - 2.0f * b.scale, 0,
                               0))
                goto done;
            bit = row_end + 1;
        }
    }
    row_count = (next_bit + 31) / 32;
    built = builder_finish(&b, diagram_width, grid_top + (float)row_count * row_height +
                                                  4.0f * b.scale);
    free(title);
    for (i = 0; i < fields.len; i++) free(TINTA_VEC_AT(PacketField, fields, i).label);
    tinta_vec_destroy(&fields);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    for (i = 0; i < fields.len; i++) free(TINTA_VEC_AT(PacketField, fields, i).label);
    tinta_vec_destroy(&fields);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}
typedef struct KanbanCard {
    char *text;
    char *ticket;
    char *assigned;
    int priority;
} KanbanCard;

typedef struct KanbanColumn {
    char *title;
    TintaVec cards;
} KanbanColumn;

static void kanban_columns_destroy(TintaVec *columns) {
    size_t i, j;
    for (i = 0; i < columns->len; i++) {
        KanbanColumn *col = TINTA_VEC_PTR(KanbanColumn, *columns, i);
        free(col->title);
        for (j = 0; j < col->cards.len; j++) {
            KanbanCard *card = TINTA_VEC_PTR(KanbanCard, col->cards, j);
            free(card->text);
            free(card->ticket);
            free(card->assigned);
        }
        tinta_vec_destroy(&col->cards);
    }
    tinta_vec_destroy(columns);
}

static char *strip_kanban_brackets(View raw) {
    char *text = dup_view(raw);
    View value;
    size_t open;
    if (!text) return NULL;
    value = view_text(text);
    open = find_char(value, '[', 0);
    if (open != SIZE_MAX && value.len && value.data[value.len - 1] == ']') {
        char *inner = clean_label(view_substr(value, open + 1, value.len - open - 2));
        free(text);
        return inner;
    }
    {
        char *cleaned = clean_label(value);
        free(text);
        return cleaned;
    }
}

static void parse_kanban_meta(char **text, KanbanCard *card) {
    View value;
    size_t at;
    char *meta;
    size_t position;
    if (!text || !*text) return;
    value = view_text(*text);
    at = rfind_text(value, "@{");
    if (at == SIZE_MAX || !value.len || value.data[value.len - 1] != '}') return;
    meta = dup_view(view_substr(value, at + 2, value.len - at - 3));
    {
        char *trimmed = dup_view(trim_view(view_substr(value, 0, at)));
        free(*text);
        *text = trimmed;
    }
    if (!meta) return;
    position = 0;
    while (position < strlen(meta)) {
        View meta_v = view_text(meta);
        size_t colon = find_char(meta_v, ':', position);
        View key_v;
        char key[32];
        size_t value_start, next = SIZE_MAX;
        char *val = NULL;
        if (colon == SIZE_MAX) break;
        key_v = trim_view(view_substr(meta_v, position, colon - position));
        keyword_lower(key_v, key, sizeof(key));
        value_start = colon + 1;
        while (value_start < meta_v.len && is_space(meta_v.data[value_start])) value_start++;
        if (value_start < meta_v.len &&
            (meta_v.data[value_start] == '\'' || meta_v.data[value_start] == '"')) {
            char quote = meta_v.data[value_start];
            size_t close = find_char(meta_v, quote, value_start + 1);
            if (close == SIZE_MAX) break;
            val = dup_view(view_substr(meta_v, value_start + 1, close - value_start - 1));
            next = find_char(meta_v, ',', close);
        } else {
            next = find_char(meta_v, ',', value_start);
            {
                size_t end = next == SIZE_MAX ? meta_v.len : next;
                val = dup_view(
                    trim_view(view_substr(meta_v, value_start, end - value_start)));
            }
        }
        if (strcmp(key, "ticket") == 0) {
            free(card->ticket);
            card->ticket = val;
            val = NULL;
        } else if (strcmp(key, "assigned") == 0) {
            free(card->assigned);
            card->assigned = val;
            val = NULL;
        } else if (strcmp(key, "priority") == 0 && val) {
            char lower[32];
            keyword_lower(view_text(val), lower, sizeof(lower));
            if (strcmp(lower, "very high") == 0) card->priority = 1;
            else if (strcmp(lower, "high") == 0) card->priority = 2;
            else if (strcmp(lower, "low") == 0) card->priority = 3;
            else if (strcmp(lower, "very low") == 0) card->priority = 4;
        }
        free(val);
        if (next == SIZE_MAX) break;
        position = next + 1;
    }
    free(meta);
}

static void kanban_priority_color(int priority, TintaMermaidPrim *prim) {
    prim->stroke = TINTA_MERMAID_ROLE_CUSTOM;
    switch (priority) {
        case 1:
            prim->custom_r = 0.86f;
            prim->custom_g = 0.22f;
            prim->custom_b = 0.27f;
            break;
        case 2:
            prim->custom_r = 0.92f;
            prim->custom_g = 0.55f;
            prim->custom_b = 0.15f;
            break;
        case 3:
            prim->custom_r = 0.25f;
            prim->custom_g = 0.55f;
            prim->custom_b = 0.85f;
            break;
        default:
            prim->custom_r = 0.55f;
            prim->custom_g = 0.55f;
            prim->custom_b = 0.58f;
            break;
    }
}

static TintaMermaidBuilt build_kanban(const char *source, size_t length,
                                      TintaMermaidMeasureFn measure, void *ctx,
                                      float scale) {
    ExtBuilder b;
    TintaVec indented, columns;
    int column_indent = -1;
    bool saw_header = false;
    size_t i, j;
    TintaMermaidTextStyle header_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle card_style = style_make(0.9f, false, false, false);
    TintaMermaidTextStyle meta_style = style_make(0.78f, false, false, false);
    float column_width, column_gap, panel_pad, card_gap, card_pad, card_width, text_width;
    float header_height, tallest = 0.0f, y;
    TintaVec card_boxes;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_indented_lines(source, length, &indented)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&columns, sizeof(KanbanColumn));
    tinta_vec_init(&card_boxes, sizeof(TintaVec));
    if (!indented.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < indented.len; i++) {
        IndentedLine entry = TINTA_VEC_AT(IndentedLine, indented, i);
        if (!saw_header) {
            if (!starts_with_word(entry.text, "kanban", NULL)) {
                builder_fail(&b, "Expected kanban header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (column_indent < 0) column_indent = entry.indent;
        if (entry.indent <= column_indent) {
            KanbanColumn column;
            memset(&column, 0, sizeof(column));
            column.title = strip_kanban_brackets(entry.text);
            tinta_vec_init(&column.cards, sizeof(KanbanCard));
            if (!column.title || !check_item_limit(&b, columns.len + 1) ||
                !tinta_vec_push(&columns, &column)) {
                free(column.title);
                tinta_vec_destroy(&column.cards);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        } else {
            KanbanCard card;
            char *text;
            if (!columns.len) {
                builder_fail(&b, "Kanban card before any column");
                goto done;
            }
            memset(&card, 0, sizeof(card));
            text = dup_view(entry.text);
            parse_kanban_meta(&text, &card);
            card.text = strip_kanban_brackets(view_text(text ? text : ""));
            free(text);
            if (!card.text ||
                !tinta_vec_push(&TINTA_VEC_AT(KanbanColumn, columns, columns.len - 1).cards,
                                &card)) {
                free(card.text);
                free(card.ticket);
                free(card.assigned);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        }
    }
    if (!columns.len) {
        builder_fail(&b, "No kanban columns");
        goto done;
    }
    column_width = 210.0f * b.scale;
    column_gap = 14.0f * b.scale;
    panel_pad = 10.0f * b.scale;
    card_gap = 8.0f * b.scale;
    card_pad = 8.0f * b.scale;
    card_width = column_width - panel_pad * 2.0f;
    text_width = card_width - card_pad * 2.0f;
    header_height = 26.0f * b.scale;
    for (i = 0; i < columns.len; i++) {
        KanbanColumn *col = TINTA_VEC_PTR(KanbanColumn, columns, i);
        TintaVec boxes;
        float total = header_height + panel_pad;
        tinta_vec_init(&boxes, sizeof(float) * 3u);
        for (j = 0; j < col->cards.len; j++) {
            KanbanCard *card = TINTA_VEC_PTR(KanbanCard, col->cards, j);
            TintaMermaidExtSize sz = measure_text(&b, card->text, &card_style, text_width);
            float box[3];
            box[0] = sz.h;
            box[1] = (card->ticket && card->ticket[0]) || (card->assigned && card->assigned[0])
                         ? 1.0f
                         : 0.0f;
            box[2] = sz.h + card_pad * 2.0f;
            if (box[1] > 0.0f)
                box[2] += measure_text(&b, "Xg", &meta_style, 0.0f).h + 2.0f * b.scale;
            total += box[2] + card_gap;
            tinta_vec_push(&boxes, box);
        }
        if (col->cards.len) total -= card_gap;
        total += panel_pad;
        tallest = maxf(tallest, total);
        tinta_vec_push(&card_boxes, &boxes);
    }
    tallest = maxf(tallest, header_height + panel_pad * 2.0f);
    y = 4.0f * b.scale;
    for (i = 0; i < columns.len; i++) {
        KanbanColumn *col = TINTA_VEC_PTR(KanbanColumn, columns, i);
        TintaVec *boxes = TINTA_VEC_PTR(TintaVec, card_boxes, i);
        float x = (float)i * (column_width + column_gap);
        float card_y = y + header_height + panel_pad;
        if (!emit_roundrect(&b, x, y, x + column_width, y + tallest, 8.0f * b.scale,
                            TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_NONE, 0, 0.0f) ||
            !emit_text_box(&b, col->title, &header_style, TINTA_MERMAID_ROLE_TEXT,
                           x + panel_pad, y + 4.0f * b.scale, x + column_width - panel_pad,
                           y + header_height, 0, 0))
            goto done;
        for (j = 0; j < col->cards.len; j++) {
            KanbanCard *card = TINTA_VEC_PTR(KanbanCard, col->cards, j);
            float *box = (float *)((char *)boxes->data + j * boxes->elem_size);
            float card_x = x + panel_pad;
            float text_h = box[0], meta_line = box[1], height = box[2];
            if (!emit_roundrect(&b, card_x, card_y, card_x + card_width, card_y + height,
                                6.0f * b.scale, TINTA_MERMAID_ROLE_BACKGROUND,
                                TINTA_MERMAID_ROLE_MUTED, 0, 1.0f * b.scale))
                goto done;
            if (card->priority != 0) {
                TintaMermaidPrim strip = prim_zero();
                strip.type = TINTA_MERMAID_PRIM_LINE;
                strip.x1 = card_x + 1.5f * b.scale;
                strip.y1 = card_y + 4.0f * b.scale;
                strip.x2 = strip.x1;
                strip.y2 = card_y + height - 4.0f * b.scale;
                kanban_priority_color(card->priority, &strip);
                strip.stroke_width = 3.0f * b.scale;
                if (!push_prim(&b, &strip)) goto done;
            }
            if (!emit_text_box(&b, card->text, &card_style, TINTA_MERMAID_ROLE_TEXT,
                               card_x + card_pad, card_y + card_pad,
                               card_x + card_width - card_pad, card_y + card_pad + text_h, -1,
                               -1))
                goto done;
            if (meta_line > 0.0f) {
                float meta_top = card_y + card_pad + text_h + 2.0f * b.scale;
                if (card->ticket && card->ticket[0] &&
                    !emit_text_box(&b, card->ticket, &meta_style, TINTA_MERMAID_ROLE_MUTED,
                                   card_x + card_pad, meta_top, card_x + card_width - card_pad,
                                   card_y + height - 2.0f * b.scale, -1, 0))
                    goto done;
                if (card->assigned && card->assigned[0] &&
                    !emit_text_box(&b, card->assigned, &meta_style, TINTA_MERMAID_ROLE_MUTED,
                                   card_x + card_pad, meta_top, card_x + card_width - card_pad,
                                   card_y + height - 2.0f * b.scale, 1, 0))
                    goto done;
            }
            card_y += height + card_gap;
        }
    }
    built = builder_finish(&b, (float)columns.len * (column_width + column_gap) - column_gap,
                           y + tallest + 4.0f * b.scale);
    for (i = 0; i < card_boxes.len; i++)
        tinta_vec_destroy(TINTA_VEC_PTR(TintaVec, card_boxes, i));
    tinta_vec_destroy(&card_boxes);
    kanban_columns_destroy(&columns);
    tinta_vec_destroy(&indented);
    return built;
done:
    for (i = 0; i < card_boxes.len; i++)
        tinta_vec_destroy(TINTA_VEC_PTR(TintaVec, card_boxes, i));
    tinta_vec_destroy(&card_boxes);
    kanban_columns_destroy(&columns);
    tinta_vec_destroy(&indented);
    return builder_finish(&b, 0, 0);
}

typedef struct TreeNode {
    char *label;
    float value;
    bool leaf;
    int indent;
    size_t parent;
    TintaVec children;
    int branch;
} TreeNode;

static void tree_nodes_destroy(TintaVec *nodes) {
    size_t i;
    for (i = 0; i < nodes->len; i++) {
        free(TINTA_VEC_AT(TreeNode, *nodes, i).label);
        tinta_vec_destroy(&TINTA_VEC_AT(TreeNode, *nodes, i).children);
    }
    tinta_vec_destroy(nodes);
}

typedef struct TreemapEmit {
    ExtBuilder *b;
    TintaVec *nodes;
} TreemapEmit;

static bool treemap_layout(TreemapEmit *ctx, size_t index, float x1, float y1, float x2,
                           float y2, int depth) {
    TreeNode *node = TINTA_VEC_PTR(TreeNode, *ctx->nodes, index);
    float scale = ctx->b->scale;
    TintaMermaidTextStyle leaf_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle value_style = style_make(0.75f, false, false, false);
    TintaMermaidTextStyle header_style = style_make(0.9f, true, false, false);
    if (node->leaf) {
        float w = x2 - x1, h = y2 - y1;
        if (!emit_rect(ctx->b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_SERIES_SOFT,
                       TINTA_MERMAID_ROLE_SERIES, node->branch, 1.2f * scale))
            return false;
        if (w > 46.0f * scale && h > 30.0f * scale) {
            char *buf = format_float_value(node->value);
            bool show_value = h > 52.0f * scale;
            float label_bottom = show_value ? (y1 + y2) * 0.5f + 2.0f * scale
                                            : y2 - 2.0f * scale;
            bool ok = emit_text_box(ctx->b, node->label, &leaf_style, TINTA_MERMAID_ROLE_TEXT,
                                    x1 + 3.0f * scale, y1 + 2.0f * scale, x2 - 3.0f * scale,
                                    label_bottom, 0, show_value ? 1 : 0);
            if (ok && show_value && buf)
                ok = emit_text_box(ctx->b, buf, &value_style, TINTA_MERMAID_ROLE_MUTED,
                                   x1 + 3.0f * scale, label_bottom, x2 - 3.0f * scale,
                                   y2 - 2.0f * scale, 0, -1);
            free(buf);
            return ok;
        }
        return true;
    }
    {
        float header = 22.0f * scale;
        float pad = 3.0f * scale;
        float inner_x1 = x1 + pad, inner_y1 = y1 + header + pad;
        float inner_x2 = x2 - pad, inner_y2 = y2 - pad;
        float total = node->value, cursor, span;
        bool horizontal;
        size_t c;
        if (!emit_rect(ctx->b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_NONE,
                       TINTA_MERMAID_ROLE_SERIES, node->branch, 1.4f * scale) ||
            !emit_rect(ctx->b, x1, y1, x2, minf(y1 + header, y2),
                       TINTA_MERMAID_ROLE_SERIES_SOFT, TINTA_MERMAID_ROLE_NONE, node->branch,
                       0.0f) ||
            !emit_text_box(ctx->b, node->label, &header_style, TINTA_MERMAID_ROLE_TEXT,
                           x1 + 5.0f * scale, y1, x2 - 5.0f * scale, minf(y1 + header, y2),
                           -1, 0))
            return false;
        if (inner_x2 <= inner_x1 || inner_y2 <= inner_y1 || total <= 0.0f) return true;
        horizontal = depth % 2 == 0;
        cursor = horizontal ? inner_x1 : inner_y1;
        span = horizontal ? inner_x2 - inner_x1 : inner_y2 - inner_y1;
        for (c = 0; c < node->children.len; c++) {
            size_t child = TINTA_VEC_AT(size_t, node->children, c);
            float extent = span * (TINTA_VEC_AT(TreeNode, *ctx->nodes, child).value / total);
            bool ok = horizontal
                          ? treemap_layout(ctx, child, cursor, inner_y1, cursor + extent,
                                           inner_y2, depth + 1)
                          : treemap_layout(ctx, child, inner_x1, cursor, inner_x2,
                                           cursor + extent, depth + 1);
            if (!ok) return false;
            cursor += extent;
        }
    }
    return true;
}

static TintaMermaidBuilt build_treemap(const char *source, size_t length,
                                       TintaMermaidMeasureFn measure, void *ctx,
                                       float scale) {
    ExtBuilder b;
    TintaVec indented, nodes, stack, roots;
    char *title = NULL;
    bool saw_header = false;
    size_t i;
    float total = 0.0f, y, width, height, x;
    TreemapEmit emit;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_indented_lines(source, length, &indented)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&nodes, sizeof(TreeNode));
    tinta_vec_init(&stack, sizeof(size_t));
    tinta_vec_init(&roots, sizeof(size_t));
    if (!indented.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < indented.len; i++) {
        IndentedLine entry = TINTA_VEC_AT(IndentedLine, indented, i);
        View line = entry.text, rest;
        TreeNode node;
        size_t class_mark, index;
        if (!saw_header) {
            if (!starts_with_word(line, "treemap-beta", NULL) &&
                !starts_with_word(line, "treemap", NULL)) {
                builder_fail(&b, "Expected treemap header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        if (starts_with_word(line, "classDef", NULL)) continue;
        class_mark = rfind_text(line, ":::");
        if (class_mark != SIZE_MAX) line = trim_view(view_substr(line, 0, class_mark));
        memset(&node, 0, sizeof(node));
        node.indent = entry.indent;
        node.parent = SIZE_MAX;
        tinta_vec_init(&node.children, sizeof(size_t));
        if (line.len && line.data[0] == '"') {
            size_t close = find_char(line, '"', 1);
            View remainder;
            if (close == SIZE_MAX) {
                tinta_vec_destroy(&node.children);
                builder_fail(&b, "Unterminated treemap label");
                goto done;
            }
            node.label = clean_label(view_substr(line, 1, close - 1));
            remainder = trim_view(view_after(line, close + 1));
            if (remainder.len) {
                if (remainder.data[0] != ':') {
                    free(node.label);
                    tinta_vec_destroy(&node.children);
                    builder_fail(&b, "Expected : after treemap label");
                    goto done;
                }
                if (!parse_float(trim_view(view_after(remainder, 1)), &node.value)) {
                    free(node.label);
                    tinta_vec_destroy(&node.children);
                    builder_fail(&b, "Bad treemap value");
                    goto done;
                }
                node.leaf = true;
            }
        } else {
            size_t colon = rfind_char(line, ':');
            if (colon != SIZE_MAX) {
                float value = 0.0f;
                if (parse_float(trim_view(view_after(line, colon + 1)), &value)) {
                    node.value = value;
                    node.leaf = true;
                    line = trim_view(view_substr(line, 0, colon));
                }
            }
            node.label = clean_label(line);
        }
        if (node.leaf && node.value < 0.0f) {
            free(node.label);
            tinta_vec_destroy(&node.children);
            builder_fail(&b, "Negative treemap value");
            goto done;
        }
        while (stack.len &&
               TINTA_VEC_AT(TreeNode, nodes, TINTA_VEC_AT(size_t, stack, stack.len - 1))
                       .indent >= node.indent)
            stack.len--;
        if (stack.len) node.parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
        if (!node.label || !check_item_limit(&b, nodes.len + 1) ||
            !tinta_vec_push(&nodes, &node)) {
            free(node.label);
            tinta_vec_destroy(&node.children);
            builder_fail(&b, "Out of memory");
            goto done;
        }
        index = nodes.len - 1;
        if (TINTA_VEC_AT(TreeNode, nodes, index).parent != SIZE_MAX) {
            size_t parent = TINTA_VEC_AT(TreeNode, nodes, index).parent;
            tinta_vec_push(&TINTA_VEC_AT(TreeNode, nodes, parent).children, &index);
        }
        tinta_vec_push(&stack, &index);
    }
    if (!nodes.len) {
        builder_fail(&b, "Empty treemap");
        goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        TreeNode *n = TINTA_VEC_PTR(TreeNode, nodes, i);
        if (n->parent == SIZE_MAX) {
            n->branch = (int)roots.len;
            tinta_vec_push(&roots, &i);
        } else {
            n->branch = TINTA_VEC_AT(TreeNode, nodes, n->parent).branch;
        }
    }
    for (i = nodes.len; i-- > 0;) {
        TreeNode *n = TINTA_VEC_PTR(TreeNode, nodes, i);
        if (n->children.len) {
            float sum = 0.0f;
            size_t c;
            for (c = 0; c < n->children.len; c++)
                sum += TINTA_VEC_AT(TreeNode, nodes, TINTA_VEC_AT(size_t, n->children, c))
                           .value;
            n->value = sum;
        } else if (!n->leaf) {
            n->value = 0.0f;
        }
    }
    for (i = 0; i < roots.len; i++)
        total += TINTA_VEC_AT(TreeNode, nodes, TINTA_VEC_AT(size_t, roots, i)).value;
    if (total <= 0.0f) {
        builder_fail(&b, "Treemap has no values");
        goto done;
    }
    y = 4.0f * b.scale;
    if (title && title[0]) {
        TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, y,
                           640.0f * b.scale, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 10.0f * b.scale;
    }
    emit.b = &b;
    emit.nodes = &nodes;
    x = 0.0f;
    width = 640.0f * b.scale;
    height = 420.0f * b.scale;
    for (i = 0; i < roots.len; i++) {
        size_t root = TINTA_VEC_AT(size_t, roots, i);
        float extent = width * (TINTA_VEC_AT(TreeNode, nodes, root).value / total);
        if (!treemap_layout(&emit, root, x, y, x + extent, y + height, 1)) goto done;
        x += extent;
    }
    built = builder_finish(&b, width, y + height + 4.0f * b.scale);
    free(title);
    tree_nodes_destroy(&nodes);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&roots);
    tinta_vec_destroy(&indented);
    return built;
done:
    free(title);
    tree_nodes_destroy(&nodes);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&roots);
    tinta_vec_destroy(&indented);
    return builder_finish(&b, 0, 0);
}
static char *radar_entry_label(View entry) {
    size_t bracket;
    entry = trim_view(entry);
    bracket = find_char(entry, '[', 0);
    if (bracket != SIZE_MAX && entry.len && entry.data[entry.len - 1] == ']') {
        View inner = trim_view(view_substr(entry, bracket + 1, entry.len - bracket - 2));
        if (inner.len >= 2 && inner.data[0] == '"' && inner.data[inner.len - 1] == '"')
            inner = view_substr(inner, 1, inner.len - 2);
        return clean_label(inner);
    }
    return clean_label(entry);
}

typedef struct RadarCurve {
    char *label;
    TintaVec values;
} RadarCurve;

static void radar_curves_destroy(TintaVec *curves) {
    size_t i;
    for (i = 0; i < curves->len; i++) {
        free(TINTA_VEC_AT(RadarCurve, *curves, i).label);
        tinta_vec_destroy(&TINTA_VEC_AT(RadarCurve, *curves, i).values);
    }
    tinta_vec_destroy(curves);
}

static TintaMermaidBuilt build_radar(const char *source, size_t length,
                                     TintaMermaidMeasureFn measure, void *ctx, float scale) {
    ExtBuilder b;
    TintaVec lines, axes, curves;
    char *title = NULL;
    float min_value = 0.0f, max_value = 0.0f;
    bool max_set = false, show_legend = false, legend_set = false, polygon_grid = false;
    bool saw_header = false;
    int ticks = 4;
    size_t i, c;
    TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
    TintaMermaidTextStyle axis_style = style_make(0.9f, false, false, false);
    TintaMermaidTextStyle legend_style = style_make(1.0f, false, false, false);
    float radius, label_pad, overhang_x = 0.0f, overhang_y = 0.0f, y, margin_x, center_x;
    float diagram_width, center_y, bottom;
    TintaVec axis_sizes;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&axes, sizeof(char *));
    tinta_vec_init(&curves, sizeof(RadarCurve));
    tinta_vec_init(&axis_sizes, sizeof(TintaMermaidExtSize));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        if (!saw_header) {
            if (!starts_with_word(line, "radar-beta", NULL) &&
                !starts_with_word(line, "radar", NULL)) {
                builder_fail(&b, "Expected radar header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
        } else if (starts_with_word(line, "axis", &rest)) {
            TintaStr8 remainder;
            size_t position = 0, start = 0, depth = 0;
            tinta_str8_init(&remainder);
            tinta_str8_append(&remainder, rest.data, rest.len);
            tinta_str8_append_char(&remainder, ',');
            for (; position < remainder.len; position++) {
                char ch = remainder.data[position];
                if (ch == '[') depth++;
                else if (ch == ']') depth--;
                else if (ch == ',' && depth == 0) {
                    View entry = trim_view(view_make(remainder.data + start, position - start));
                    if (entry.len) {
                        char *label = radar_entry_label(entry);
                        if (!label || !tinta_vec_push(&axes, &label)) {
                            free(label);
                            tinta_str8_destroy(&remainder);
                            builder_fail(&b, "Out of memory");
                            goto done;
                        }
                    }
                    start = position + 1;
                }
            }
            tinta_str8_destroy(&remainder);
        } else if (starts_with_word(line, "curve", &rest)) {
            size_t brace = find_char(rest, '{', 0);
            RadarCurve curve;
            TintaStr8 values;
            size_t start = 0, p;
            if (brace == SIZE_MAX || !rest.len || rest.data[rest.len - 1] != '}') {
                builder_fail(&b, "Expected curve values");
                goto done;
            }
            memset(&curve, 0, sizeof(curve));
            curve.label = radar_entry_label(view_substr(rest, 0, brace));
            tinta_vec_init(&curve.values, sizeof(float));
            tinta_str8_init(&values);
            tinta_str8_append(&values, rest.data + brace + 1, rest.len - brace - 2);
            tinta_str8_append_char(&values, ',');
            for (p = 0; p < values.len; p++) {
                if (values.data[p] != ',') continue;
                {
                    View piece = trim_view(view_make(values.data + start, p - start));
                    size_t colon;
                    float number = 0.0f;
                    start = p + 1;
                    if (!piece.len) continue;
                    colon = rfind_char(piece, ':');
                    if (colon != SIZE_MAX) piece = trim_view(view_after(piece, colon + 1));
                    if (!parse_float(piece, &number)) {
                        tinta_str8_destroy(&values);
                        free(curve.label);
                        tinta_vec_destroy(&curve.values);
                        builder_fail(&b, "Bad curve value");
                        goto done;
                    }
                    tinta_vec_push(&curve.values, &number);
                }
            }
            tinta_str8_destroy(&values);
            if (!check_item_limit(&b, curves.len + 1) || !tinta_vec_push(&curves, &curve)) {
                free(curve.label);
                tinta_vec_destroy(&curve.values);
                builder_fail(&b, "Out of memory");
                goto done;
            }
        } else if (starts_with_word(line, "max", &rest)) {
            if (!parse_float(rest, &max_value)) {
                builder_fail(&b, "Bad max");
                goto done;
            }
            max_set = true;
        } else if (starts_with_word(line, "min", &rest)) {
            if (!parse_float(rest, &min_value)) {
                builder_fail(&b, "Bad min");
                goto done;
            }
        } else if (starts_with_word(line, "ticks", &rest)) {
            if (!parse_int(rest, &ticks) || ticks < 1) {
                builder_fail(&b, "Bad ticks");
                goto done;
            }
        } else if (starts_with_word(line, "graticule", &rest)) {
            polygon_grid = view_eq_text(trim_view(rest), "polygon");
        } else if (starts_with_word(line, "showLegend", &rest)) {
            show_legend = !view_eq_text(trim_view(rest), "false");
            legend_set = true;
        } else {
            builder_fail(&b, "Unknown radar statement");
            goto done;
        }
    }
    if (axes.len < 3) {
        builder_fail(&b, "Radar needs at least three axes");
        goto done;
    }
    if (!curves.len) {
        builder_fail(&b, "Radar has no curves");
        goto done;
    }
    for (c = 0; c < curves.len; c++) {
        RadarCurve *curve = TINTA_VEC_PTR(RadarCurve, curves, c);
        size_t v;
        if (curve->values.len != axes.len) {
            builder_fail(&b, "Curve values do not match the axes");
            goto done;
        }
        for (v = 0; v < curve->values.len; v++)
            if (!max_set) max_value = maxf(max_value, TINTA_VEC_AT(float, curve->values, v));
    }
    if (max_value <= min_value) max_value = min_value + 1.0f;
    if (!legend_set) show_legend = curves.len > 1;
    radius = 110.0f * b.scale;
    label_pad = 14.0f * b.scale;
    for (i = 0; i < axes.len; i++) {
        TintaMermaidExtSize sz =
            measure_text(&b, TINTA_VEC_AT(char *, axes, i), &axis_style, 0.0f);
        tinta_vec_push(&axis_sizes, &sz);
        overhang_x = maxf(overhang_x, sz.w);
        overhang_y = maxf(overhang_y, sz.h);
    }
    y = 4.0f * b.scale;
    margin_x = radius + label_pad + overhang_x + 6.0f * b.scale;
    center_x = margin_x;
    diagram_width = margin_x * 2.0f;
    if (title && title[0]) {
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, y,
                           diagram_width, y + sz.h, 0, 0))
            goto done;
        y += sz.h + 10.0f * b.scale;
    }
    center_y = y + radius + label_pad + overhang_y;
    for (i = 1; i <= (size_t)ticks; i++) {
        float fraction = (float)i / (float)ticks;
        if (polygon_grid) {
            TintaMermaidExtPoint *pts =
                (TintaMermaidExtPoint *)malloc(axes.len * sizeof(TintaMermaidExtPoint));
            size_t a;
            if (!pts) {
                builder_fail(&b, "Out of memory");
                goto done;
            }
            for (a = 0; a < axes.len; a++) {
                float angle = -EXT_PI * 0.5f + (float)a * (2.0f * EXT_PI / (float)axes.len);
                pts[a].x = center_x + radius * fraction * cosf(angle);
                pts[a].y = center_y + radius * fraction * sinf(angle);
            }
            if (!emit_poly_pts(&b, pts, axes.len, TINTA_MERMAID_ROLE_NONE,
                               TINTA_MERMAID_ROLE_MUTED, 0, 1.0f * b.scale)) {
                free(pts);
                goto done;
            }
            free(pts);
        } else if (!emit_ellipse(&b, center_x - radius * fraction, center_y - radius * fraction,
                                 center_x + radius * fraction, center_y + radius * fraction,
                                 TINTA_MERMAID_ROLE_NONE, TINTA_MERMAID_ROLE_MUTED, 0,
                                 1.0f * b.scale)) {
            goto done;
        }
    }
    for (i = 0; i < axes.len; i++) {
        float angle = -EXT_PI * 0.5f + (float)i * (2.0f * EXT_PI / (float)axes.len);
        float dx = cosf(angle), dy = sinf(angle);
        TintaMermaidExtSize sz = TINTA_VEC_AT(TintaMermaidExtSize, axis_sizes, i);
        float label_x = center_x + (radius + label_pad) * dx + dx * sz.w * 0.5f;
        float label_y = center_y + (radius + label_pad) * dy + dy * sz.h * 0.5f;
        if (!emit_line(&b, center_x, center_y, center_x + radius * dx, center_y + radius * dy,
                       TINTA_MERMAID_ROLE_MUTED, 0, 1.0f * b.scale, false, false, false) ||
            !emit_text_box(&b, TINTA_VEC_AT(char *, axes, i), &axis_style,
                           TINTA_MERMAID_ROLE_TEXT, label_x - sz.w * 0.5f - 2.0f * b.scale,
                           label_y - sz.h * 0.5f, label_x + sz.w * 0.5f + 2.0f * b.scale,
                           label_y + sz.h * 0.5f, 0, 0))
            goto done;
    }
    for (c = 0; c < curves.len; c++) {
        RadarCurve *curve = TINTA_VEC_PTR(RadarCurve, curves, c);
        TintaMermaidExtPoint *pts =
            (TintaMermaidExtPoint *)malloc(axes.len * sizeof(TintaMermaidExtPoint));
        size_t a;
        if (!pts) {
            builder_fail(&b, "Out of memory");
            goto done;
        }
        for (a = 0; a < axes.len; a++) {
            float fraction = clampf((TINTA_VEC_AT(float, curve->values, a) - min_value) /
                                        (max_value - min_value),
                                    0.0f, 1.0f);
            float angle = -EXT_PI * 0.5f + (float)a * (2.0f * EXT_PI / (float)axes.len);
            pts[a].x = center_x + radius * fraction * cosf(angle);
            pts[a].y = center_y + radius * fraction * sinf(angle);
        }
        if (!emit_poly_pts(&b, pts, axes.len, TINTA_MERMAID_ROLE_SERIES_SOFT,
                           TINTA_MERMAID_ROLE_SERIES, (int)c, 2.0f * b.scale)) {
            free(pts);
            goto done;
        }
        free(pts);
    }
    bottom = center_y + radius + label_pad + overhang_y;
    if (show_legend) {
        float swatch = 12.0f * b.scale, legend_width = 0.0f, row_height = swatch, row_gap;
        float legend_height, legend_x, legend_y;
        TintaVec legend_sizes;
        tinta_vec_init(&legend_sizes, sizeof(TintaMermaidExtSize));
        for (c = 0; c < curves.len; c++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(RadarCurve, curves, c).label, &legend_style,
                             0.0f);
            tinta_vec_push(&legend_sizes, &sz);
            legend_width = maxf(legend_width, sz.w + swatch + 10.0f * b.scale);
            row_height = maxf(row_height, sz.h);
        }
        row_gap = 8.0f * b.scale;
        legend_height = (float)curves.len * row_height + (float)(curves.len - 1) * row_gap;
        legend_x = diagram_width + 8.0f * b.scale;
        legend_y = center_y - legend_height * 0.5f;
        for (c = 0; c < curves.len; c++) {
            float row_top = legend_y + (float)c * (row_height + row_gap);
            if (!emit_roundrect(&b, legend_x, row_top + (row_height - swatch) * 0.5f,
                                legend_x + swatch,
                                row_top + (row_height - swatch) * 0.5f + swatch,
                                3.0f * b.scale, TINTA_MERMAID_ROLE_SERIES,
                                TINTA_MERMAID_ROLE_NONE, (int)c, 0.0f) ||
                !emit_text_box(&b, TINTA_VEC_AT(RadarCurve, curves, c).label, &legend_style,
                               TINTA_MERMAID_ROLE_TEXT, legend_x + swatch + 10.0f * b.scale,
                               row_top, legend_x + legend_width + 8.0f * b.scale,
                               row_top + row_height, -1, 0)) {
                tinta_vec_destroy(&legend_sizes);
                goto done;
            }
        }
        tinta_vec_destroy(&legend_sizes);
        diagram_width = legend_x + legend_width + 8.0f * b.scale;
        bottom = maxf(bottom, legend_y + legend_height);
    }
    built = builder_finish(&b, diagram_width, bottom + 4.0f * b.scale);
    normalize_left(&built);
    free(title);
    free_string_vec(&axes);
    radar_curves_destroy(&curves);
    tinta_vec_destroy(&axis_sizes);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    free_string_vec(&axes);
    radar_curves_destroy(&curves);
    tinta_vec_destroy(&axis_sizes);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct SankeyNode {
    char *name;
    float in, out;
    int column;
    float y, height, in_offset, out_offset;
} SankeyNode;

typedef struct SankeyLink {
    size_t from, to;
    float value;
} SankeyLink;

static View sankey_field(View line, size_t *position, TintaStr8 *storage, bool *ok) {
    *ok = true;
    while (*position < line.len && is_space(line.data[*position])) (*position)++;
    if (*position < line.len && line.data[*position] == '"') {
        tinta_str8_clear(storage);
        (*position)++;
        while (*position < line.len) {
            if (line.data[*position] == '"') {
                if (*position + 1 < line.len && line.data[*position + 1] == '"') {
                    tinta_str8_append_char(storage, '"');
                    *position += 2;
                    continue;
                }
                (*position)++;
                break;
            }
            tinta_str8_append_char(storage, line.data[(*position)++]);
        }
        while (*position < line.len && line.data[*position] != ',') (*position)++;
        if (*position < line.len) (*position)++;
        return view_make(storage->data, storage->len);
    }
    {
        size_t comma = find_char(line, ',', *position);
        size_t end = comma == SIZE_MAX ? line.len : comma;
        View field = trim_view(view_substr(line, *position, end - *position));
        *position = comma == SIZE_MAX ? line.len : comma + 1;
        if (!field.len) *ok = false;
        return field;
    }
}

static size_t sankey_node_index(TintaVec *nodes, View name) {
    size_t i;
    SankeyNode node;
    for (i = 0; i < nodes->len; i++)
        if (view_eq_text(name, TINTA_VEC_AT(SankeyNode, *nodes, i).name)) return i;
    memset(&node, 0, sizeof(node));
    node.name = dup_view(name);
    node.column = -1;
    tinta_vec_push(nodes, &node);
    return nodes->len - 1;
}

static TintaMermaidBuilt build_sankey(const char *source, size_t length,
                                      TintaMermaidMeasureFn measure, void *ctx,
                                      float scale) {
    ExtBuilder b;
    TintaVec lines, nodes, links;
    bool saw_header = false;
    size_t i, pass;
    int column_count = 0;
    float *column_sum = NULL;
    int *column_nodes = NULL;
    float *column_cursor = NULL;
    float pixel_per_unit = 1.0f, bar_width, column_step, max_right = 0.0f, max_bottom = 0.0f;
    TintaMermaidTextStyle label_style = style_make(0.85f, false, false, false);
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&nodes, sizeof(SankeyNode));
    tinta_vec_init(&links, sizeof(SankeyLink));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        size_t position = 0;
        TintaStr8 s1, s2, s3;
        bool ok = true;
        View from, to, value_field;
        SankeyLink link;
        if (!saw_header) {
            if (!starts_with_word(line, "sankey-beta", NULL) &&
                !starts_with_word(line, "sankey", NULL)) {
                builder_fail(&b, "Expected sankey header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        tinta_str8_init(&s1);
        tinta_str8_init(&s2);
        tinta_str8_init(&s3);
        from = sankey_field(line, &position, &s1, &ok);
        if (!ok) {
            tinta_str8_destroy(&s1);
            tinta_str8_destroy(&s2);
            tinta_str8_destroy(&s3);
            builder_fail(&b, "Bad sankey row");
            goto done;
        }
        to = sankey_field(line, &position, &s2, &ok);
        if (!ok) {
            tinta_str8_destroy(&s1);
            tinta_str8_destroy(&s2);
            tinta_str8_destroy(&s3);
            builder_fail(&b, "Bad sankey row");
            goto done;
        }
        value_field = sankey_field(line, &position, &s3, &ok);
        memset(&link, 0, sizeof(link));
        if (!parse_float(value_field, &link.value)) {
            tinta_str8_destroy(&s1);
            tinta_str8_destroy(&s2);
            tinta_str8_destroy(&s3);
            builder_fail(&b, "Bad sankey value");
            goto done;
        }
        if (link.value <= 0.0f) {
            tinta_str8_destroy(&s1);
            tinta_str8_destroy(&s2);
            tinta_str8_destroy(&s3);
            builder_fail(&b, "Sankey values must be positive");
            goto done;
        }
        if (!check_item_limit(&b, nodes.len + 2)) {
            tinta_str8_destroy(&s1);
            tinta_str8_destroy(&s2);
            tinta_str8_destroy(&s3);
            goto done;
        }
        link.from = sankey_node_index(&nodes, from);
        link.to = sankey_node_index(&nodes, to);
        TINTA_VEC_AT(SankeyNode, nodes, link.from).out += link.value;
        TINTA_VEC_AT(SankeyNode, nodes, link.to).in += link.value;
        tinta_vec_push(&links, &link);
        tinta_str8_destroy(&s1);
        tinta_str8_destroy(&s2);
        tinta_str8_destroy(&s3);
    }
    if (!links.len) {
        builder_fail(&b, "No sankey links");
        goto done;
    }
    for (pass = 0; pass <= nodes.len; pass++) {
        bool changed = false;
        for (i = 0; i < links.len; i++) {
            SankeyLink *link = TINTA_VEC_PTR(SankeyLink, links, i);
            SankeyNode *from = TINTA_VEC_PTR(SankeyNode, nodes, link->from);
            SankeyNode *to = TINTA_VEC_PTR(SankeyNode, nodes, link->to);
            int required = from->column < 0 ? 1 : from->column + 1;
            if (from->column < 0) {
                from->column = 0;
                changed = true;
            }
            if (to->column < required) {
                to->column = required;
                changed = true;
            }
        }
        if (!changed) break;
        if (pass == nodes.len) {
            builder_fail(&b, "Sankey links form a cycle");
            goto done;
        }
    }
    for (i = 0; i < nodes.len; i++)
        column_count = column_count > TINTA_VEC_AT(SankeyNode, nodes, i).column + 1
                           ? column_count
                           : TINTA_VEC_AT(SankeyNode, nodes, i).column + 1;
    column_sum = (float *)calloc((size_t)column_count, sizeof(float));
    column_nodes = (int *)calloc((size_t)column_count, sizeof(int));
    column_cursor = (float *)calloc((size_t)column_count, sizeof(float));
    if (!column_sum || !column_nodes || !column_cursor) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        SankeyNode *n = TINTA_VEC_PTR(SankeyNode, nodes, i);
        column_sum[n->column] += maxf(n->in, n->out);
        column_nodes[n->column]++;
    }
    for (i = 0; i < (size_t)column_count; i++) {
        float gaps = (float)(column_nodes[i] - 1) * 12.0f * b.scale;
        float available = 340.0f * b.scale - gaps;
        if (column_sum[i] > 0.0f)
            pixel_per_unit = i == 0 ? available / column_sum[i]
                                    : minf(pixel_per_unit, available / column_sum[i]);
    }
    for (i = 0; i < (size_t)column_count; i++) column_cursor[i] = 4.0f * b.scale;
    bar_width = 14.0f * b.scale;
    column_step = (170.0f + 14.0f) * b.scale;
    for (i = 0; i < nodes.len; i++) {
        SankeyNode *n = TINTA_VEC_PTR(SankeyNode, nodes, i);
        n->height = maxf(2.0f * b.scale, maxf(n->in, n->out) * pixel_per_unit);
        n->y = column_cursor[n->column];
        column_cursor[n->column] += n->height + 12.0f * b.scale;
    }
    for (i = 0; i < links.len; i++) {
        SankeyLink *link = TINTA_VEC_PTR(SankeyLink, links, i);
        SankeyNode *from = TINTA_VEC_PTR(SankeyNode, nodes, link->from);
        SankeyNode *to = TINTA_VEC_PTR(SankeyNode, nodes, link->to);
        float thickness = link->value * pixel_per_unit;
        float x0 = (float)from->column * column_step + bar_width;
        float x1 = (float)to->column * column_step;
        float y0 = from->y + from->out_offset;
        float y1 = to->y + to->in_offset;
        TintaMermaidExtPoint pts[34];
        int step;
        from->out_offset += thickness;
        to->in_offset += thickness;
        for (step = 0; step <= 16; step++) {
            float t = (float)step / 16.0f;
            float ease = t * t * (3.0f - 2.0f * t);
            pts[step].x = x0 + (x1 - x0) * t;
            pts[step].y = y0 + (y1 - y0) * ease;
        }
        for (step = 16; step >= 0; step--) {
            float t = (float)step / 16.0f;
            float ease = t * t * (3.0f - 2.0f * t);
            pts[17 + (16 - step)].x = x0 + (x1 - x0) * t;
            pts[17 + (16 - step)].y = y0 + (y1 - y0) * ease + thickness;
        }
        if (!emit_poly_pts(&b, pts, 34, TINTA_MERMAID_ROLE_SERIES_SOFT,
                           TINTA_MERMAID_ROLE_NONE, (int)link->from, 0.0f))
            goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        SankeyNode *n = TINTA_VEC_PTR(SankeyNode, nodes, i);
        float x = (float)n->column * column_step;
        TintaMermaidExtSize sz = measure_text(&b, n->name, &label_style, 0.0f);
        bool last = n->column == column_count - 1;
        float cx = n->y + n->height * 0.5f;
        if (!emit_rect(&b, x, n->y, x + bar_width, n->y + n->height, TINTA_MERMAID_ROLE_SERIES,
                       TINTA_MERMAID_ROLE_NONE, (int)i, 0.0f))
            goto done;
        if (last) {
            if (!emit_text_box(&b, n->name, &label_style, TINTA_MERMAID_ROLE_TEXT,
                               x - sz.w - 8.0f * b.scale, cx - sz.h * 0.5f, x - 4.0f * b.scale,
                               cx + sz.h * 0.5f, 1, 0))
                goto done;
        } else if (!emit_text_box(&b, n->name, &label_style, TINTA_MERMAID_ROLE_TEXT,
                                  x + bar_width + 4.0f * b.scale, cx - sz.h * 0.5f,
                                  x + bar_width + 8.0f * b.scale + sz.w, cx + sz.h * 0.5f, -1,
                                  0)) {
            goto done;
        }
        max_right = maxf(max_right, x + bar_width);
        max_bottom = maxf(max_bottom, n->y + n->height);
    }
    built = builder_finish(&b, max_right + 4.0f * b.scale, max_bottom + 8.0f * b.scale);
    normalize_left(&built);
    free(column_sum);
    free(column_nodes);
    free(column_cursor);
    for (i = 0; i < nodes.len; i++) free(TINTA_VEC_AT(SankeyNode, nodes, i).name);
    tinta_vec_destroy(&nodes);
    tinta_vec_destroy(&links);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(column_sum);
    free(column_nodes);
    free(column_cursor);
    for (i = 0; i < nodes.len; i++) free(TINTA_VEC_AT(SankeyNode, nodes, i).name);
    tinta_vec_destroy(&nodes);
    tinta_vec_destroy(&links);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}
typedef enum BlockShape {
    BLOCK_RECT,
    BLOCK_ROUNDED,
    BLOCK_STADIUM,
    BLOCK_CYLINDER,
    BLOCK_CIRCLE,
    BLOCK_DIAMOND,
    BLOCK_HEXAGON,
    BLOCK_ARROW_RIGHT,
    BLOCK_ARROW_LEFT,
    BLOCK_ARROW_UP,
    BLOCK_ARROW_DOWN,
    BLOCK_ARROW_X,
    BLOCK_ARROW_Y
} BlockShape;

typedef struct BlockItem {
    char *id;
    char *label;
    BlockShape shape;
    int span;
    bool space;
    bool container;
    int columns;
    TintaVec children;
    float x1, y1, x2, y2;
} BlockItem;

typedef struct BlockEdge {
    char *from;
    char *to;
    char *label;
    bool arrow;
} BlockEdge;

typedef struct ContainerMetrics {
    float cell_width;
    TintaVec row_heights;
    int columns;
} ContainerMetrics;

static void block_items_destroy(TintaVec *items) {
    size_t i;
    for (i = 0; i < items->len; i++) {
        BlockItem *it = TINTA_VEC_PTR(BlockItem, *items, i);
        free(it->id);
        free(it->label);
        tinta_vec_destroy(&it->children);
    }
    tinta_vec_destroy(items);
}

static void block_edges_destroy(TintaVec *edges) {
    size_t i;
    for (i = 0; i < edges->len; i++) {
        BlockEdge *e = TINTA_VEC_PTR(BlockEdge, *edges, i);
        free(e->from);
        free(e->to);
        free(e->label);
    }
    tinta_vec_destroy(edges);
}

static bool block_tokens(View line, TintaVec *tokens) {
    size_t start = SIZE_MAX;
    int depth = 0;
    bool in_quote = false;
    size_t i;
    if (!tinta_vec_init(tokens, sizeof(View))) return false;
    for (i = 0; i < line.len; i++) {
        char c = line.data[i];
        if (in_quote) {
            if (c == '"') in_quote = false;
            continue;
        }
        if (c == '"') {
            in_quote = true;
            if (start == SIZE_MAX) start = i;
            continue;
        }
        if (c == '[' || c == '(' || c == '{' || c == '<') depth++;
        if (c == ']' || c == ')' || c == '}' || c == '>') {
            if (depth > 0) depth--;
        }
        if (is_space(c) && depth == 0) {
            if (start != SIZE_MAX) {
                View tok = view_substr(line, start, i - start);
                if (!tinta_vec_push(tokens, &tok)) {
                    tinta_vec_destroy(tokens);
                    return false;
                }
                start = SIZE_MAX;
            }
        } else if (start == SIZE_MAX) {
            start = i;
        }
    }
    if (start != SIZE_MAX) {
        View tok = view_after(line, start);
        if (!tinta_vec_push(tokens, &tok)) {
            tinta_vec_destroy(tokens);
            return false;
        }
    }
    return true;
}

static bool is_edge_token(View token) {
    size_t i;
    if (token.len < 2) return false;
    for (i = 0; i < token.len; i++) {
        char c = token.data[i];
        if (c != '-' && c != '>' && c != '.') return false;
    }
    return true;
}

static bool token_ends(View token, const char *text) {
    return view_ends(token, text);
}

static bool parse_block_item(View token, BlockItem *item) {
    size_t colon = rfind_char(token, ':');
    size_t angle;
    struct {
        const char *open;
        const char *close;
        BlockShape shape;
    } delimiters[] = {
        {"([", "])", BLOCK_STADIUM},
        {"[(", ")]", BLOCK_CYLINDER},
        {"((", "))", BLOCK_CIRCLE},
        {"{{", "}}", BLOCK_HEXAGON},
        {"[", "]", BLOCK_RECT},
        {"(", ")", BLOCK_ROUNDED},
        {"{", "}", BLOCK_DIAMOND},
    };
    size_t d;
    memset(item, 0, sizeof(*item));
    item->span = 1;
    item->columns = -1;
    tinta_vec_init(&item->children, sizeof(size_t));
    if (colon != SIZE_MAX) {
        View tail = view_after(token, colon + 1);
        bool numeric = tail.len > 0;
        size_t i;
        for (i = 0; i < tail.len; i++) {
            if (!isdigit((unsigned char)tail.data[i])) numeric = false;
        }
        if (numeric && parse_int(tail, &item->span) && item->span >= 1)
            token = view_substr(token, 0, colon);
    }
    if (!token.len) return false;
    if (view_eq_text(token, "space")) {
        item->space = true;
        return true;
    }
    angle = find_text(token, "<[", 0);
    if (angle != SIZE_MAX && token.len && token.data[token.len - 1] == ')') {
        size_t close = find_text(token, "]>(", angle);
        char dir[16];
        if (close == SIZE_MAX) return false;
        item->id = dup_view(view_substr(token, 0, angle));
        item->label = unquote_view(view_substr(token, angle + 2, close - angle - 2));
        keyword_lower(view_substr(token, close + 3, token.len - close - 4), dir, sizeof(dir));
        if (strcmp(dir, "right") == 0) item->shape = BLOCK_ARROW_RIGHT;
        else if (strcmp(dir, "left") == 0) item->shape = BLOCK_ARROW_LEFT;
        else if (strcmp(dir, "up") == 0) item->shape = BLOCK_ARROW_UP;
        else if (strcmp(dir, "down") == 0) item->shape = BLOCK_ARROW_DOWN;
        else if (strcmp(dir, "x") == 0) item->shape = BLOCK_ARROW_X;
        else if (strcmp(dir, "y") == 0) item->shape = BLOCK_ARROW_Y;
        else return false;
        return true;
    }
    for (d = 0; d < sizeof(delimiters) / sizeof(delimiters[0]); d++) {
        size_t open_len = strlen(delimiters[d].open);
        size_t close_len = strlen(delimiters[d].close);
        size_t open = find_text(token, delimiters[d].open, 0);
        if (open == SIZE_MAX || token.len < open + open_len + close_len) continue;
        if (!token_ends(token, delimiters[d].close)) continue;
        item->id = dup_view(view_substr(token, 0, open));
        item->label = unquote_view(view_substr(token, open + open_len,
                                               token.len - close_len - open - open_len));
        item->shape = delimiters[d].shape;
        if (item->id && !item->id[0]) {
            free(item->id);
            item->id = dup_cstr(item->label ? item->label : "");
        }
        return true;
    }
    {
        size_t i;
        for (i = 0; i < token.len; i++)
            if (is_space(token.data[i])) return false;
    }
    item->id = dup_view(token);
    item->label = dup_view(token);
    return item->id != NULL;
}

static float block_metrics_height(const ContainerMetrics *m) {
    float total = 0.0f;
    size_t i;
    for (i = 0; i < m->row_heights.len; i++)
        total += TINTA_VEC_AT(float, m->row_heights, i);
    return total;
}

static ContainerMetrics measure_container(ExtBuilder *b, TintaVec *items, size_t container);

static void measure_item(ExtBuilder *b, TintaVec *items, size_t index, float *cell_width,
                         float *height) {
    BlockItem *item = TINTA_VEC_PTR(BlockItem, *items, index);
    float scale = b->scale;
    if (item->space) {
        *cell_width = 76.0f * 0.5f * scale;
        *height = 40.0f * 0.6f * scale;
        return;
    }
    if (item->container) {
        ContainerMetrics metrics = measure_container(b, items, index);
        *cell_width = (metrics.cell_width * (float)metrics.columns +
                       (10.0f * 2.0f + 6.0f) * scale) /
                      (float)item->span;
        *height = block_metrics_height(&metrics) + (10.0f * 2.0f + 18.0f) * scale;
        tinta_vec_destroy(&metrics.row_heights);
        return;
    }
    {
        TintaMermaidTextStyle style = style_make(0.95f, false, false, false);
        TintaMermaidExtSize size = measure_text(b, item->label ? item->label : "", &style,
                                               150.0f * scale);
        float pad = 26.0f * scale;
        if (item->shape == BLOCK_DIAMOND) pad = 44.0f * scale;
        if (item->shape == BLOCK_HEXAGON) pad = 40.0f * scale;
        if (item->shape == BLOCK_CIRCLE) pad = 34.0f * scale;
        if (item->shape >= BLOCK_ARROW_RIGHT) pad = 44.0f * scale;
        *cell_width = maxf(76.0f * scale, size.w + pad) / (float)item->span;
        *height = maxf(40.0f * scale, size.h + 18.0f * scale);
        if (item->shape == BLOCK_DIAMOND) *height *= 1.35f;
        if (item->shape == BLOCK_CIRCLE) *height = maxf(*height, size.w + pad);
    }
}

static ContainerMetrics measure_container(ExtBuilder *b, TintaVec *items, size_t container) {
    ContainerMetrics metrics;
    BlockItem *item = TINTA_VEC_PTR(BlockItem, *items, container);
    int total_cells = 0, cell = 0;
    float row_height = 0.0f;
    size_t i;
    memset(&metrics, 0, sizeof(metrics));
    tinta_vec_init(&metrics.row_heights, sizeof(float));
    for (i = 0; i < item->children.len; i++)
        total_cells += TINTA_VEC_AT(BlockItem, *items,
                                    TINTA_VEC_AT(size_t, item->children, i))
                           .span;
    metrics.columns = item->columns > 0 ? item->columns : (total_cells > 0 ? total_cells : 1);
    for (i = 0; i < item->children.len; i++) {
        size_t child = TINTA_VEC_AT(size_t, item->children, i);
        float child_cell = 0.0f, child_height = 0.0f;
        measure_item(b, items, child, &child_cell, &child_height);
        metrics.cell_width = maxf(metrics.cell_width, child_cell);
        if (cell + TINTA_VEC_AT(BlockItem, *items, child).span > metrics.columns && cell > 0) {
            tinta_vec_push(&metrics.row_heights, &row_height);
            row_height = 0.0f;
            cell = 0;
        }
        row_height = maxf(row_height, child_height);
        cell += TINTA_VEC_AT(BlockItem, *items, child).span;
        if (cell >= metrics.columns) {
            tinta_vec_push(&metrics.row_heights, &row_height);
            row_height = 0.0f;
            cell = 0;
        }
    }
    if (cell > 0) tinta_vec_push(&metrics.row_heights, &row_height);
    if (!metrics.row_heights.len) {
        float zero = 0.0f;
        tinta_vec_push(&metrics.row_heights, &zero);
    }
    metrics.cell_width = maxf(metrics.cell_width, 76.0f * b->scale * 0.5f);
    return metrics;
}

static bool emit_block_leaf(ExtBuilder *b, BlockItem *item) {
    float scale = b->scale;
    float x1 = item->x1, y1 = item->y1, x2 = item->x2, y2 = item->y2;
    float w = x2 - x1, h = y2 - y1;
    TintaMermaidTextStyle style = style_make(0.95f, false, false, false);
    float inset_x = 4.0f * scale;
    if (item->shape == BLOCK_ROUNDED) {
        if (!emit_roundrect(b, x1, y1, x2, y2, 8.0f * scale, TINTA_MERMAID_ROLE_FILL,
                            TINTA_MERMAID_ROLE_STROKE, 0, 1.5f * scale))
            return false;
    } else if (item->shape == BLOCK_STADIUM) {
        if (!emit_roundrect(b, x1, y1, x2, y2, h * 0.5f, TINTA_MERMAID_ROLE_FILL,
                            TINTA_MERMAID_ROLE_STROKE, 0, 1.5f * scale))
            return false;
    } else if (item->shape == BLOCK_CIRCLE) {
        float d = minf(w, h);
        float cx = (x1 + x2) * 0.5f, cy = (y1 + y2) * 0.5f;
        if (!emit_ellipse(b, cx - d * 0.5f, cy - d * 0.5f, cx + d * 0.5f, cy + d * 0.5f,
                          TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE, 0,
                          1.5f * scale))
            return false;
    } else if (item->shape == BLOCK_CYLINDER) {
        TintaMermaidPrim paint = prim_zero();
        paint.fill = TINTA_MERMAID_ROLE_FILL;
        paint.stroke = TINTA_MERMAID_ROLE_STROKE;
        paint.stroke_width = 1.5f * scale;
        if (!emit_cylinder(b, &paint, x1, y1, x2, y2, minf(12.0f * scale, h * 0.3f)))
            return false;
    } else if (item->shape == BLOCK_DIAMOND) {
        TintaMermaidExtPoint pts[4];
        pts[0].x = (x1 + x2) * 0.5f;
        pts[0].y = y1;
        pts[1].x = x2;
        pts[1].y = (y1 + y2) * 0.5f;
        pts[2].x = (x1 + x2) * 0.5f;
        pts[2].y = y2;
        pts[3].x = x1;
        pts[3].y = (y1 + y2) * 0.5f;
        if (!emit_poly_pts(b, pts, 4, TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE, 0,
                           1.5f * scale))
            return false;
        inset_x = w * 0.16f;
    } else if (item->shape == BLOCK_HEXAGON) {
        TintaMermaidExtPoint pts[6];
        float inset = w * 0.16f;
        pts[0].x = x1 + inset;
        pts[0].y = y1;
        pts[1].x = x2 - inset;
        pts[1].y = y1;
        pts[2].x = x2;
        pts[2].y = (y1 + y2) * 0.5f;
        pts[3].x = x2 - inset;
        pts[3].y = y2;
        pts[4].x = x1 + inset;
        pts[4].y = y2;
        pts[5].x = x1;
        pts[5].y = (y1 + y2) * 0.5f;
        if (!emit_poly_pts(b, pts, 6, TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE, 0,
                           1.5f * scale))
            return false;
        inset_x = w * 0.16f;
    } else if (item->shape >= BLOCK_ARROW_RIGHT) {
        TintaMermaidExtPoint pts[10];
        size_t n = 0;
        float head = minf(24.0f * scale, w * 0.3f);
        float waist = h * 0.28f;
        float cy = (y1 + y2) * 0.5f;
        if (item->shape == BLOCK_ARROW_RIGHT) {
            pts[n].x = x1; pts[n++].y = cy - waist;
            pts[n].x = x2 - head; pts[n++].y = cy - waist;
            pts[n].x = x2 - head; pts[n++].y = y1;
            pts[n].x = x2; pts[n++].y = cy;
            pts[n].x = x2 - head; pts[n++].y = y2;
            pts[n].x = x2 - head; pts[n++].y = cy + waist;
            pts[n].x = x1; pts[n++].y = cy + waist;
        } else if (item->shape == BLOCK_ARROW_LEFT) {
            pts[n].x = x2; pts[n++].y = cy - waist;
            pts[n].x = x1 + head; pts[n++].y = cy - waist;
            pts[n].x = x1 + head; pts[n++].y = y1;
            pts[n].x = x1; pts[n++].y = cy;
            pts[n].x = x1 + head; pts[n++].y = y2;
            pts[n].x = x1 + head; pts[n++].y = cy + waist;
            pts[n].x = x2; pts[n++].y = cy + waist;
        } else if (item->shape == BLOCK_ARROW_X) {
            pts[n].x = x1 + head; pts[n++].y = cy - waist;
            pts[n].x = x2 - head; pts[n++].y = cy - waist;
            pts[n].x = x2 - head; pts[n++].y = y1;
            pts[n].x = x2; pts[n++].y = cy;
            pts[n].x = x2 - head; pts[n++].y = y2;
            pts[n].x = x2 - head; pts[n++].y = cy + waist;
            pts[n].x = x1 + head; pts[n++].y = cy + waist;
            pts[n].x = x1 + head; pts[n++].y = y2;
            pts[n].x = x1; pts[n++].y = cy;
            pts[n].x = x1 + head; pts[n++].y = y1;
        } else if (item->shape == BLOCK_ARROW_UP) {
            float head_v = minf(20.0f * scale, h * 0.35f);
            float waist_w = w * 0.28f;
            float cx = (x1 + x2) * 0.5f;
            pts[n].x = cx - waist_w; pts[n++].y = y2;
            pts[n].x = cx - waist_w; pts[n++].y = y1 + head_v;
            pts[n].x = x1; pts[n++].y = y1 + head_v;
            pts[n].x = cx; pts[n++].y = y1;
            pts[n].x = x2; pts[n++].y = y1 + head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y1 + head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y2;
        } else if (item->shape == BLOCK_ARROW_DOWN) {
            float head_v = minf(20.0f * scale, h * 0.35f);
            float waist_w = w * 0.28f;
            float cx = (x1 + x2) * 0.5f;
            pts[n].x = cx - waist_w; pts[n++].y = y1;
            pts[n].x = cx - waist_w; pts[n++].y = y2 - head_v;
            pts[n].x = x1; pts[n++].y = y2 - head_v;
            pts[n].x = cx; pts[n++].y = y2;
            pts[n].x = x2; pts[n++].y = y2 - head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y2 - head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y1;
        } else {
            float head_v = minf(20.0f * scale, h * 0.3f);
            float waist_w = w * 0.28f;
            float cx = (x1 + x2) * 0.5f;
            pts[n].x = cx - waist_w; pts[n++].y = y1 + head_v;
            pts[n].x = x1; pts[n++].y = y1 + head_v;
            pts[n].x = cx; pts[n++].y = y1;
            pts[n].x = x2; pts[n++].y = y1 + head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y1 + head_v;
            pts[n].x = cx + waist_w; pts[n++].y = y2 - head_v;
            pts[n].x = x2; pts[n++].y = y2 - head_v;
            pts[n].x = cx; pts[n++].y = y2;
            pts[n].x = x1; pts[n++].y = y2 - head_v;
            pts[n].x = cx - waist_w; pts[n++].y = y2 - head_v;
        }
        if (!emit_poly_pts(b, pts, n, TINTA_MERMAID_ROLE_ACCENT_SOFT,
                           TINTA_MERMAID_ROLE_STROKE, 0, 1.5f * scale))
            return false;
    } else if (!emit_rect(b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_FILL,
                          TINTA_MERMAID_ROLE_STROKE, 0, 1.5f * scale)) {
        return false;
    }
    if (item->label && item->label[0])
        return emit_text_box(b, item->label, &style, TINTA_MERMAID_ROLE_TEXT, x1 + inset_x, y1,
                             x2 - inset_x, y2, 0, 0);
    return true;
}

static bool emit_block_container(ExtBuilder *b, TintaVec *items, size_t container, float x1,
                                 float y1, float x2, float y2, TintaStringMap *index) {
    ContainerMetrics metrics = measure_container(b, items, container);
    (void)y2;
    BlockItem *item = TINTA_VEC_PTR(BlockItem, *items, container);
    float scale = b->scale;
    float cell_width = (x2 - x1) / (float)metrics.columns;
    int cell = 0;
    size_t row = 0, i;
    float row_top = y1;
    for (i = 0; i < item->children.len; i++) {
        size_t child_i = TINTA_VEC_AT(size_t, item->children, i);
        BlockItem *child = TINTA_VEC_PTR(BlockItem, *items, child_i);
        float row_height, cx1, cx2, cy1, cy2;
        bool wrapped;
        if (cell + child->span > metrics.columns && cell > 0) {
            row_top += TINTA_VEC_AT(float, metrics.row_heights, row);
            row++;
            cell = 0;
        }
        row_height = row < metrics.row_heights.len ? TINTA_VEC_AT(float, metrics.row_heights, row)
                                                   : 0.0f;
        cx1 = x1 + (float)cell * cell_width + 6.0f * scale * 0.5f;
        cx2 = x1 + (float)(cell + child->span) * cell_width - 6.0f * scale * 0.5f;
        cy1 = row_top + 6.0f * scale * 0.5f;
        cy2 = row_top + row_height - 6.0f * scale * 0.5f;
        cell += child->span;
        wrapped = cell >= metrics.columns;
        if (!child->space) {
            child->x1 = cx1;
            child->y1 = cy1;
            child->x2 = cx2;
            child->y2 = cy2;
            if (child->id && child->id[0])
                tinta_map_set(index, child->id, strlen(child->id), child_i);
            if (child->container) {
                float pad = 10.0f * scale;
                if (!emit_roundrect(b, cx1, cy1, cx2, cy2, 8.0f * scale,
                                    TINTA_MERMAID_ROLE_ACCENT_SOFT, TINTA_MERMAID_ROLE_STROKE,
                                    0, 1.2f * scale) ||
                    !emit_block_container(b, items, child_i, cx1 + pad, cy1 + pad, cx2 - pad,
                                          cy2 - pad, index)) {
                    tinta_vec_destroy(&metrics.row_heights);
                    return false;
                }
            } else if (!emit_block_leaf(b, child)) {
                tinta_vec_destroy(&metrics.row_heights);
                return false;
            }
        }
        if (wrapped) {
            row_top += row_height;
            row++;
            cell = 0;
        }
    }
    tinta_vec_destroy(&metrics.row_heights);
    return true;
}

static TintaMermaidBuilt build_block(const char *source, size_t length,
                                     TintaMermaidMeasureFn measure, void *ctx, float scale) {
    ExtBuilder b;
    TintaVec lines, items, edges, stack;
    bool saw_header = false;
    size_t i;
    BlockItem root;
    ContainerMetrics metrics;
    TintaStringMap index;
    float top;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&items, sizeof(BlockItem));
    tinta_vec_init(&edges, sizeof(BlockEdge));
    tinta_vec_init(&stack, sizeof(size_t));
    tinta_map_init(&index);
    memset(&root, 0, sizeof(root));
    root.container = true;
    root.columns = -1;
    root.span = 1;
    tinta_vec_init(&root.children, sizeof(size_t));
    tinta_vec_push(&items, &root);
    {
        size_t zero = 0;
        tinta_vec_push(&stack, &zero);
    }
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        TintaVec tokens;
        bool edge_line = false;
        size_t t;
        if (!saw_header) {
            if (!starts_with_word(line, "block-beta", NULL) &&
                !starts_with_word(line, "block", NULL)) {
                builder_fail(&b, "Expected block header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "columns", &rest)) {
            int cols = 0;
            if (!parse_int(rest, &cols)) {
                builder_fail(&b, "Bad columns");
                goto done;
            }
            TINTA_VEC_AT(BlockItem, items, TINTA_VEC_AT(size_t, stack, stack.len - 1))
                .columns = cols;
            continue;
        }
        if (starts_with_word(line, "style", NULL) || starts_with_word(line, "class", NULL) ||
            starts_with_word(line, "classDef", NULL))
            continue;
        if (view_eq_text(line, "end")) {
            if (stack.len <= 1) {
                builder_fail(&b, "Unmatched end");
                goto done;
            }
            stack.len--;
            continue;
        }
        if (!block_tokens(line, &tokens)) {
            builder_fail(&b, "Out of memory");
            goto done;
        }
        for (t = 0; t < tokens.len; t++)
            if (is_edge_token(TINTA_VEC_AT(View, tokens, t))) edge_line = true;
        if (edge_line) {
            BlockEdge edge;
            memset(&edge, 0, sizeof(edge));
            if (tokens.len == 3 && is_edge_token(TINTA_VEC_AT(View, tokens, 1))) {
                edge.from = dup_view(TINTA_VEC_AT(View, tokens, 0));
                edge.to = dup_view(TINTA_VEC_AT(View, tokens, 2));
                edge.arrow = find_char(TINTA_VEC_AT(View, tokens, 1), '>', 0) != SIZE_MAX;
            } else if (tokens.len == 5 && is_edge_token(TINTA_VEC_AT(View, tokens, 1)) &&
                       is_edge_token(TINTA_VEC_AT(View, tokens, 3))) {
                edge.from = dup_view(TINTA_VEC_AT(View, tokens, 0));
                edge.label = unquote_view(TINTA_VEC_AT(View, tokens, 2));
                edge.to = dup_view(TINTA_VEC_AT(View, tokens, 4));
                edge.arrow = find_char(TINTA_VEC_AT(View, tokens, 3), '>', 0) != SIZE_MAX;
            } else {
                tinta_vec_destroy(&tokens);
                builder_fail(&b, "Unsupported block edge");
                goto done;
            }
            tinta_vec_push(&edges, &edge);
            tinta_vec_destroy(&tokens);
            continue;
        }
        for (t = 0; t < tokens.len; t++) {
            View token = TINTA_VEC_AT(View, tokens, t);
            if (view_starts(token, "block:")) {
                BlockItem container;
                View spec = view_after(token, 6);
                size_t colon = find_char(spec, ':', 0);
                size_t parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
                size_t idx;
                memset(&container, 0, sizeof(container));
                container.container = true;
                container.span = 1;
                container.columns = -1;
                tinta_vec_init(&container.children, sizeof(size_t));
                if (colon != SIZE_MAX) {
                    if (!parse_int(view_after(spec, colon + 1), &container.span)) {
                        tinta_vec_destroy(&container.children);
                        tinta_vec_destroy(&tokens);
                        builder_fail(&b, "Bad block span");
                        goto done;
                    }
                    spec = view_substr(spec, 0, colon);
                }
                container.id = dup_view(spec);
                if (!check_item_limit(&b, items.len + 1) || !tinta_vec_push(&items, &container)) {
                    free(container.id);
                    tinta_vec_destroy(&container.children);
                    tinta_vec_destroy(&tokens);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                idx = items.len - 1;
                tinta_vec_push(&TINTA_VEC_AT(BlockItem, items, parent).children, &idx);
                tinta_vec_push(&stack, &idx);
                continue;
            }
            if (view_eq_text(token, "end")) {
                if (stack.len <= 1) {
                    tinta_vec_destroy(&tokens);
                    builder_fail(&b, "Unmatched end");
                    goto done;
                }
                stack.len--;
                continue;
            }
            {
                BlockItem parsed;
                size_t parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
                size_t idx;
                if (!parse_block_item(token, &parsed)) {
                    free(parsed.id);
                    free(parsed.label);
                    tinta_vec_destroy(&parsed.children);
                    tinta_vec_destroy(&tokens);
                    builder_fail(&b, "Unsupported block statement");
                    goto done;
                }
                if (!check_item_limit(&b, items.len + 1) || !tinta_vec_push(&items, &parsed)) {
                    free(parsed.id);
                    free(parsed.label);
                    tinta_vec_destroy(&parsed.children);
                    tinta_vec_destroy(&tokens);
                    builder_fail(&b, "Out of memory");
                    goto done;
                }
                idx = items.len - 1;
                tinta_vec_push(&TINTA_VEC_AT(BlockItem, items, parent).children, &idx);
            }
        }
        tinta_vec_destroy(&tokens);
    }
    if (TINTA_VEC_AT(BlockItem, items, 0).children.len == 0) {
        builder_fail(&b, "Empty block diagram");
        goto done;
    }
    metrics = measure_container(&b, &items, 0);
    top = 4.0f * b.scale;
    if (!emit_block_container(&b, &items, 0, 0.0f, top, metrics.cell_width * (float)metrics.columns,
                              top + block_metrics_height(&metrics), &index)) {
        tinta_vec_destroy(&metrics.row_heights);
        goto done;
    }
    for (i = 0; i < edges.len; i++) {
        BlockEdge *edge = TINTA_VEC_PTR(BlockEdge, edges, i);
        size_t from_i, to_i;
        BlockItem *from, *to;
        float fx, fy, tx, ty;
        TintaMermaidExtPoint start, endp;
        if (!edge->from || !edge->to ||
            !tinta_map_get(&index, edge->from, strlen(edge->from), &from_i) ||
            !tinta_map_get(&index, edge->to, strlen(edge->to), &to_i)) {
            tinta_vec_destroy(&metrics.row_heights);
            builder_fail(&b, "Unknown block in edge");
            goto done;
        }
        from = TINTA_VEC_PTR(BlockItem, items, from_i);
        to = TINTA_VEC_PTR(BlockItem, items, to_i);
        fx = (from->x1 + from->x2) * 0.5f;
        fy = (from->y1 + from->y2) * 0.5f;
        tx = (to->x1 + to->x2) * 0.5f;
        ty = (to->y1 + to->y2) * 0.5f;
        start = clip_to_rect(fx, fy, tx, ty, from->x1, from->y1, from->x2, from->y2);
        endp = clip_to_rect(tx, ty, fx, fy, to->x1, to->y1, to->x2, to->y2);
        if (!emit_line(&b, start.x, start.y, endp.x, endp.y, TINTA_MERMAID_ROLE_MUTED, 0,
                       1.4f * b.scale, false, edge->arrow, false)) {
            tinta_vec_destroy(&metrics.row_heights);
            goto done;
        }
        if (edge->label && edge->label[0]) {
            TintaMermaidTextStyle style = style_make(0.82f, false, false, false);
            TintaMermaidExtSize sz = measure_text(&b, edge->label, &style, 0.0f);
            float cx = (start.x + endp.x) * 0.5f;
            float cy = (start.y + endp.y) * 0.5f;
            if (!emit_roundrect(&b, cx - sz.w * 0.5f - 5.0f * b.scale,
                                cy - sz.h * 0.5f - 2.0f * b.scale,
                                cx + sz.w * 0.5f + 5.0f * b.scale,
                                cy + sz.h * 0.5f + 2.0f * b.scale, 4.0f * b.scale,
                                TINTA_MERMAID_ROLE_BACKGROUND, TINTA_MERMAID_ROLE_MUTED, 0,
                                1.0f * b.scale) ||
                !emit_text_box(&b, edge->label, &style, TINTA_MERMAID_ROLE_TEXT,
                               cx - sz.w * 0.5f - 5.0f * b.scale,
                               cy - sz.h * 0.5f - 2.0f * b.scale,
                               cx + sz.w * 0.5f + 5.0f * b.scale,
                               cy + sz.h * 0.5f + 2.0f * b.scale, 0, 0)) {
                tinta_vec_destroy(&metrics.row_heights);
                goto done;
            }
        }
    }
    built = builder_finish(&b, metrics.cell_width * (float)metrics.columns,
                           top + block_metrics_height(&metrics) + 4.0f * b.scale);
    tinta_vec_destroy(&metrics.row_heights);
    tinta_map_destroy(&index);
    block_edges_destroy(&edges);
    block_items_destroy(&items);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&lines);
    return built;
done:
    tinta_map_destroy(&index);
    block_edges_destroy(&edges);
    block_items_destroy(&items);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct ReqNode {
    char *name;
    char *type_name;
    TintaVec body_lines;
    int rank;
    float x, y, width, height;
} ReqNode;

typedef struct ReqEdge {
    size_t from, to;
    char *label;
} ReqEdge;

static const char *k_req_types[] = {
    "requirement",          "functionalRequirement", "interfaceRequirement",
    "performanceRequirement", "physicalRequirement", "designConstraint", "element"};

static const char *k_req_relations[] = {
    "contains", "copies", "derives", "satisfies", "verifies", "refines", "traces"};

static void req_nodes_destroy(TintaVec *nodes) {
    size_t i;
    for (i = 0; i < nodes->len; i++) {
        free(TINTA_VEC_AT(ReqNode, *nodes, i).name);
        free(TINTA_VEC_AT(ReqNode, *nodes, i).type_name);
        free_string_vec(&TINTA_VEC_AT(ReqNode, *nodes, i).body_lines);
    }
    tinta_vec_destroy(nodes);
}

static size_t req_find(TintaVec *nodes, View name) {
    size_t i;
    for (i = 0; i < nodes->len; i++)
        if (view_eq_text(name, TINTA_VEC_AT(ReqNode, *nodes, i).name)) return i;
    return SIZE_MAX;
}

static TintaMermaidBuilt build_requirement(const char *source, size_t length,
                                           TintaMermaidMeasureFn measure, void *ctx,
                                           float scale) {
    ExtBuilder b;
    TintaVec lines, nodes, edges;
    bool saw_header = false;
    size_t open_node = SIZE_MAX, i, pass, exterior_lane = 0;
    TintaMermaidTextStyle stereo_style = style_make(0.8f, false, true, false);
    TintaMermaidTextStyle name_style = style_make(1.0f, true, false, false);
    TintaMermaidTextStyle body_style = style_make(0.85f, false, false, false);
    float pad_x, pad_y, body_wrap, node_gap, rank_gap, diagram_width = 0.0f, right_extent, y;
    int max_rank = 0;
    float *row_widths = NULL, *row_heights = NULL, *row_cursor = NULL, *row_top = NULL;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&nodes, sizeof(ReqNode));
    tinta_vec_init(&edges, sizeof(ReqEdge));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        size_t t, dash, arrow;
        bool matched = false;
        if (!saw_header) {
            if (!starts_with_word(line, "requirementDiagram", NULL)) {
                builder_fail(&b, "Expected requirementDiagram header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (open_node != SIZE_MAX) {
            size_t colon;
            View key_v, value_v;
            char key[32];
            const char *shown = NULL;
            char *body;
            if (view_eq_text(line, "}")) {
                open_node = SIZE_MAX;
                continue;
            }
            colon = find_char(line, ':', 0);
            if (colon == SIZE_MAX) {
                builder_fail(&b, "Expected key: value");
                goto done;
            }
            key_v = trim_view(view_substr(line, 0, colon));
            value_v = trim_view(view_after(line, colon + 1));
            keyword_lower(key_v, key, sizeof(key));
            if (strcmp(key, "id") == 0) shown = "Id";
            else if (strcmp(key, "text") == 0) shown = "Text";
            else if (strcmp(key, "risk") == 0) shown = "Risk";
            else if (strcmp(key, "verifymethod") == 0) shown = "Verification";
            else if (strcmp(key, "type") == 0) shown = "Type";
            else if (strcmp(key, "docref") == 0) shown = "Doc Ref";
            if (!shown) {
                builder_fail(&b, "Unknown requirement field");
                goto done;
            }
            {
                char *value = dup_view(value_v);
                body = concat3(shown, ": ", value ? value : "");
                free(value);
            }
            if (!body || !tinta_vec_push(&TINTA_VEC_AT(ReqNode, nodes, open_node).body_lines,
                                         &body)) {
                free(body);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        for (t = 0; t < sizeof(k_req_types) / sizeof(k_req_types[0]); t++) {
            View rest;
            ReqNode node;
            if (!starts_with_word(line, k_req_types[t], &rest)) continue;
            matched = true;
            if (rest.len && rest.data[rest.len - 1] == '{')
                rest = trim_view(view_substr(rest, 0, rest.len - 1));
            memset(&node, 0, sizeof(node));
            tinta_vec_init(&node.body_lines, sizeof(char *));
            node.name = dup_view(rest);
            node.type_name = dup_cstr(k_req_types[t]);
            if (!node.name || !node.name[0]) {
                free(node.name);
                free(node.type_name);
                tinta_vec_destroy(&node.body_lines);
                builder_fail(&b, "Requirement without a name");
                goto done;
            }
            if (!check_item_limit(&b, nodes.len + 1) || !tinta_vec_push(&nodes, &node)) {
                free(node.name);
                free(node.type_name);
                free_string_vec(&node.body_lines);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            open_node = nodes.len - 1;
            break;
        }
        if (matched) continue;
        dash = find_text(line, " - ", 0);
        arrow = find_text(line, "-> ", 0);
        if (dash != SIZE_MAX && arrow != SIZE_MAX && arrow > dash) {
            View from = trim_view(view_substr(line, 0, dash));
            View relation = trim_view(view_substr(line, dash + 3, arrow - dash - 3));
            View to;
            bool known = false;
            size_t from_i, to_i, r;
            ReqEdge edge;
            if (relation.len && relation.data[relation.len - 1] == '-')
                relation = trim_view(view_substr(relation, 0, relation.len - 1));
            to = trim_view(view_after(line, arrow + 3));
            for (r = 0; r < sizeof(k_req_relations) / sizeof(k_req_relations[0]); r++)
                if (view_eq_text(relation, k_req_relations[r])) known = true;
            from_i = req_find(&nodes, from);
            to_i = req_find(&nodes, to);
            if (!known || from_i == SIZE_MAX || to_i == SIZE_MAX) {
                builder_fail(&b, "Unsupported requirement relation");
                goto done;
            }
            memset(&edge, 0, sizeof(edge));
            edge.from = from_i;
            edge.to = to_i;
            edge.label = concat3("<<", k_req_relations[0], ">>");
            free(edge.label);
            {
                char rel[32];
                size_t n = relation.len < 31 ? relation.len : 31;
                memcpy(rel, relation.data, n);
                rel[n] = 0;
                edge.label = concat3("<<", rel, ">>");
            }
            tinta_vec_push(&edges, &edge);
            continue;
        }
        builder_fail(&b, "Unsupported requirement statement");
        goto done;
    }
    if (!nodes.len) {
        builder_fail(&b, "Empty requirement diagram");
        goto done;
    }
    for (pass = 0; pass <= nodes.len; pass++) {
        bool changed = false;
        for (i = 0; i < edges.len; i++) {
            ReqEdge *e = TINTA_VEC_PTR(ReqEdge, edges, i);
            if (TINTA_VEC_AT(ReqNode, nodes, e->to).rank <
                TINTA_VEC_AT(ReqNode, nodes, e->from).rank + 1) {
                TINTA_VEC_AT(ReqNode, nodes, e->to).rank =
                    TINTA_VEC_AT(ReqNode, nodes, e->from).rank + 1;
                changed = true;
            }
        }
        if (!changed) break;
        if (pass == nodes.len) {
            builder_fail(&b, "Requirement relations form a cycle");
            goto done;
        }
    }
    pad_x = 12.0f * b.scale;
    pad_y = 8.0f * b.scale;
    body_wrap = 220.0f * b.scale;
    for (i = 0; i < nodes.len; i++) {
        ReqNode *n = TINTA_VEC_PTR(ReqNode, nodes, i);
        char *stereotype = concat3("<<", n->type_name, ">>");
        TintaMermaidExtSize stereo_sz = measure_text(&b, stereotype ? stereotype : "",
                                                    &stereo_style, 0.0f);
        TintaMermaidExtSize name_sz = measure_text(&b, n->name, &name_style, 0.0f);
        float width = maxf(stereo_sz.w, name_sz.w);
        float height = stereo_sz.h + name_sz.h + 6.0f * b.scale;
        size_t k;
        for (k = 0; k < n->body_lines.len; k++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(char *, n->body_lines, k), &body_style,
                             body_wrap);
            width = maxf(width, minf(sz.w, body_wrap));
            height += sz.h + 2.0f * b.scale;
        }
        n->width = maxf(170.0f * b.scale, width + pad_x * 2.0f);
        n->height = height + pad_y * 2.0f + 4.0f * b.scale;
        free(stereotype);
        if (n->rank > max_rank) max_rank = n->rank;
    }
    node_gap = 30.0f * b.scale;
    rank_gap = 64.0f * b.scale;
    row_widths = (float *)calloc((size_t)max_rank + 1, sizeof(float));
    row_heights = (float *)calloc((size_t)max_rank + 1, sizeof(float));
    row_cursor = (float *)calloc((size_t)max_rank + 1, sizeof(float));
    row_top = (float *)calloc((size_t)max_rank + 1, sizeof(float));
    if (!row_widths || !row_heights || !row_cursor || !row_top) {
        builder_fail(&b, "Out of memory");
        goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        ReqNode *n = TINTA_VEC_PTR(ReqNode, nodes, i);
        row_widths[n->rank] += n->width + node_gap;
        row_heights[n->rank] = maxf(row_heights[n->rank], n->height);
    }
    for (i = 0; i <= (size_t)max_rank; i++)
        diagram_width = maxf(diagram_width, row_widths[i] - node_gap);
    y = 4.0f * b.scale;
    for (i = 0; i <= (size_t)max_rank; i++) {
        row_cursor[i] = (diagram_width - (row_widths[i] - node_gap)) * 0.5f;
        row_top[i] = y;
        y += row_heights[i] + rank_gap;
    }
    for (i = 0; i < nodes.len; i++) {
        ReqNode *n = TINTA_VEC_PTR(ReqNode, nodes, i);
        n->x = row_cursor[n->rank];
        n->y = row_top[n->rank];
        row_cursor[n->rank] += n->width + node_gap;
    }
    right_extent = diagram_width;
    for (i = 0; i < edges.len; i++) {
        ReqEdge *e = TINTA_VEC_PTR(ReqEdge, edges, i);
        ReqNode *from = TINTA_VEC_PTR(ReqNode, nodes, e->from);
        ReqNode *to = TINTA_VEC_PTR(ReqNode, nodes, e->to);
        float fx = from->x + from->width * 0.5f;
        float fy = from->y + from->height * 0.5f;
        float tx = to->x + to->width * 0.5f;
        float ty = to->y + to->height * 0.5f;
        int rank_span = to->rank - from->rank;
        float cx, cy;
        TintaMermaidTextStyle label_style = style_make(0.78f, false, true, false);
        TintaMermaidExtSize sz = measure_text(&b, e->label ? e->label : "", &label_style, 0.0f);
        if (rank_span > 1 || rank_span < -1) {
            float lane = diagram_width + (24.0f + (float)exterior_lane++ * 14.0f) * b.scale;
            if (!emit_line(&b, from->x + from->width, fy, lane, fy, TINTA_MERMAID_ROLE_MUTED, 0,
                           1.3f * b.scale, true, false, false) ||
                !emit_line(&b, lane, fy, lane, ty, TINTA_MERMAID_ROLE_MUTED, 0, 1.3f * b.scale,
                           true, false, false) ||
                !emit_line(&b, lane, ty, to->x + to->width, ty, TINTA_MERMAID_ROLE_MUTED, 0,
                           1.3f * b.scale, true, false, true))
                goto done;
            cx = lane;
            cy = (fy + ty) * 0.5f;
            right_extent = maxf(right_extent, lane + 8.0f * b.scale);
            cx += sz.w * 0.5f + 8.0f * b.scale;
            right_extent = maxf(right_extent, cx + sz.w * 0.5f + 8.0f * b.scale);
        } else {
            TintaMermaidExtPoint start =
                clip_to_rect(fx, fy, tx, ty, from->x, from->y, from->x + from->width,
                             from->y + from->height);
            TintaMermaidExtPoint endp =
                clip_to_rect(tx, ty, fx, fy, to->x, to->y, to->x + to->width, to->y + to->height);
            if (!emit_line(&b, start.x, start.y, endp.x, endp.y, TINTA_MERMAID_ROLE_MUTED, 0,
                           1.3f * b.scale, true, false, true))
                goto done;
            cx = (start.x + endp.x) * 0.5f;
            cy = (start.y + endp.y) * 0.5f;
        }
        if (!emit_rect(&b, cx - sz.w * 0.5f - 4.0f * b.scale, cy - sz.h * 0.5f - 1.0f * b.scale,
                       cx + sz.w * 0.5f + 4.0f * b.scale, cy + sz.h * 0.5f + 1.0f * b.scale,
                       TINTA_MERMAID_ROLE_BACKGROUND, TINTA_MERMAID_ROLE_NONE, 0, 0.0f) ||
            !emit_text_box(&b, e->label, &label_style, TINTA_MERMAID_ROLE_MUTED,
                           cx - sz.w * 0.5f - 4.0f * b.scale, cy - sz.h * 0.5f - 1.0f * b.scale,
                           cx + sz.w * 0.5f + 4.0f * b.scale, cy + sz.h * 0.5f + 1.0f * b.scale,
                           0, 0))
            goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        ReqNode *n = TINTA_VEC_PTR(ReqNode, nodes, i);
        char *stereotype = concat3("<<", n->type_name, ">>");
        float text_y = n->y + pad_y;
        TintaMermaidExtSize stereo_sz, name_sz;
        size_t k;
        if (!emit_rect(&b, n->x, n->y, n->x + n->width, n->y + n->height, TINTA_MERMAID_ROLE_FILL,
                       TINTA_MERMAID_ROLE_STROKE, 0, 1.4f * b.scale)) {
            free(stereotype);
            goto done;
        }
        stereo_sz = measure_text(&b, stereotype ? stereotype : "", &stereo_style, 0.0f);
        if (!emit_text_box(&b, stereotype, &stereo_style, TINTA_MERMAID_ROLE_MUTED, n->x + pad_x,
                           text_y, n->x + n->width - pad_x, text_y + stereo_sz.h, 0, 0)) {
            free(stereotype);
            goto done;
        }
        text_y += stereo_sz.h;
        name_sz = measure_text(&b, n->name, &name_style, 0.0f);
        if (!emit_text_box(&b, n->name, &name_style, TINTA_MERMAID_ROLE_TEXT, n->x + pad_x, text_y,
                           n->x + n->width - pad_x, text_y + name_sz.h, 0, 0)) {
            free(stereotype);
            goto done;
        }
        text_y += name_sz.h + 6.0f * b.scale;
        if (!emit_line(&b, n->x, text_y - 3.0f * b.scale, n->x + n->width, text_y - 3.0f * b.scale,
                       TINTA_MERMAID_ROLE_STROKE, 0, 1.0f * b.scale, false, false, false)) {
            free(stereotype);
            goto done;
        }
        for (k = 0; k < n->body_lines.len; k++) {
            TintaMermaidExtSize sz =
                measure_text(&b, TINTA_VEC_AT(char *, n->body_lines, k), &body_style,
                             n->width - pad_x * 2.0f);
            if (!emit_text_box(&b, TINTA_VEC_AT(char *, n->body_lines, k), &body_style,
                               TINTA_MERMAID_ROLE_TEXT, n->x + pad_x, text_y,
                               n->x + n->width - pad_x, text_y + sz.h, -1, -1)) {
                free(stereotype);
                goto done;
            }
            text_y += sz.h + 2.0f * b.scale;
        }
        free(stereotype);
    }
    built = builder_finish(&b, right_extent,
                           row_top[max_rank] + row_heights[max_rank] + 8.0f * b.scale);
    normalize_left(&built);
    free(row_widths);
    free(row_heights);
    free(row_cursor);
    free(row_top);
    for (i = 0; i < edges.len; i++) free(TINTA_VEC_AT(ReqEdge, edges, i).label);
    tinta_vec_destroy(&edges);
    req_nodes_destroy(&nodes);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(row_widths);
    free(row_heights);
    free(row_cursor);
    free(row_top);
    for (i = 0; i < edges.len; i++) free(TINTA_VEC_AT(ReqEdge, edges, i).label);
    tinta_vec_destroy(&edges);
    req_nodes_destroy(&nodes);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}
typedef enum C4Kind { C4_PERSON, C4_SYSTEM, C4_CONTAINER, C4_COMPONENT } C4Kind;

typedef struct C4Element {
    char *alias;
    char *label;
    char *techn;
    char *descr;
    C4Kind kind;
    bool external, db, queue;
    float x, y, width, height;
} C4Element;

typedef struct C4Member {
    bool is_element;
    size_t index;
} C4Member;

typedef struct C4Boundary {
    char *label;
    char *type;
    TintaVec members;
    size_t parent;
    float x, y, width, height;
} C4Boundary;

typedef struct C4Rel {
    char *from;
    char *to;
    char *label;
    char *techn;
    bool bidirectional;
} C4Rel;

typedef struct C4Colors {
    float bg_r, bg_g, bg_b, fg_r, fg_g, fg_b;
} C4Colors;

static View c4_keyword(View line) {
    size_t end = 0;
    while (end < line.len &&
           (isalnum((unsigned char)line.data[end]) || line.data[end] == '_'))
        end++;
    return view_substr(line, 0, end);
}

static C4Colors c4_palette(const C4Element *e) {
    C4Colors c;
    if (e->kind == C4_PERSON) {
        if (e->external) {
            c.bg_r = 0.41f; c.bg_g = 0.41f; c.bg_b = 0.41f;
        } else {
            c.bg_r = 0.031f; c.bg_g = 0.259f; c.bg_b = 0.482f;
        }
        c.fg_r = c.fg_g = c.fg_b = 1.0f;
        return c;
    }
    if (e->kind == C4_CONTAINER) {
        if (e->external) {
            c.bg_r = 0.70f; c.bg_g = 0.70f; c.bg_b = 0.70f;
            c.fg_r = c.fg_g = c.fg_b = 0.10f;
        } else {
            c.bg_r = 0.263f; c.bg_g = 0.553f; c.bg_b = 0.835f;
            c.fg_r = c.fg_g = c.fg_b = 1.0f;
        }
        return c;
    }
    if (e->kind == C4_COMPONENT) {
        if (e->external) {
            c.bg_r = 0.80f; c.bg_g = 0.80f; c.bg_b = 0.80f;
            c.fg_r = c.fg_g = c.fg_b = 0.10f;
        } else {
            c.bg_r = 0.522f; c.bg_g = 0.733f; c.bg_b = 0.941f;
            c.fg_r = c.fg_g = c.fg_b = 0.08f;
        }
        return c;
    }
    if (e->external) {
        c.bg_r = 0.60f; c.bg_g = 0.60f; c.bg_b = 0.60f;
        c.fg_r = c.fg_g = c.fg_b = 1.0f;
    } else {
        c.bg_r = 0.067f; c.bg_g = 0.408f; c.bg_b = 0.741f;
        c.fg_r = c.fg_g = c.fg_b = 1.0f;
    }
    return c;
}

static void c4_elements_destroy(TintaVec *elements) {
    size_t i;
    for (i = 0; i < elements->len; i++) {
        C4Element *e = TINTA_VEC_PTR(C4Element, *elements, i);
        free(e->alias);
        free(e->label);
        free(e->techn);
        free(e->descr);
    }
    tinta_vec_destroy(elements);
}

static void c4_boundaries_destroy(TintaVec *boundaries) {
    size_t i;
    for (i = 0; i < boundaries->len; i++) {
        C4Boundary *b = TINTA_VEC_PTR(C4Boundary, *boundaries, i);
        free(b->label);
        free(b->type);
        tinta_vec_destroy(&b->members);
    }
    tinta_vec_destroy(boundaries);
}

static void c4_rels_destroy(TintaVec *rels) {
    size_t i;
    for (i = 0; i < rels->len; i++) {
        C4Rel *r = TINTA_VEC_PTR(C4Rel, *rels, i);
        free(r->from);
        free(r->to);
        free(r->label);
        free(r->techn);
    }
    tinta_vec_destroy(rels);
}

static void c4_measure_boundary(TintaVec *elements, TintaVec *boundaries, size_t index,
                               float member_gap_x, float member_gap_y, float boundary_pad,
                               float boundary_label_space) {
    C4Boundary *boundary = TINTA_VEC_PTR(C4Boundary, *boundaries, index);
    float width = 0.0f, height = 0.0f, row_width = 0.0f, row_height = 0.0f;
    int in_row = 0;
    size_t i;
    for (i = 0; i < boundary->members.len; i++) {
        C4Member m = TINTA_VEC_AT(C4Member, boundary->members, i);
        float w, h;
        if (!m.is_element) {
            c4_measure_boundary(elements, boundaries, m.index, member_gap_x, member_gap_y,
                                boundary_pad, boundary_label_space);
            w = TINTA_VEC_AT(C4Boundary, *boundaries, m.index).width;
            h = TINTA_VEC_AT(C4Boundary, *boundaries, m.index).height;
        } else {
            w = TINTA_VEC_AT(C4Element, *elements, m.index).width;
            h = TINTA_VEC_AT(C4Element, *elements, m.index).height;
        }
        if (in_row == 3) {
            width = maxf(width, row_width - member_gap_x);
            height += row_height + member_gap_y;
            row_width = 0.0f;
            row_height = 0.0f;
            in_row = 0;
        }
        row_width += w + member_gap_x;
        row_height = maxf(row_height, h);
        in_row++;
    }
    width = maxf(width, row_width - member_gap_x);
    height += row_height;
    if (index == 0) {
        boundary->width = width;
        boundary->height = height;
    } else {
        boundary->width = width + boundary_pad * 2.0f;
        boundary->height = height + boundary_pad * 2.0f + boundary_label_space;
    }
}

static void c4_place_boundary(TintaVec *elements, TintaVec *boundaries, size_t index, float x,
                             float y, float member_gap_x, float member_gap_y,
                             float boundary_pad) {
    C4Boundary *boundary = TINTA_VEC_PTR(C4Boundary, *boundaries, index);
    float inner_x = index == 0 ? x : x + boundary_pad;
    float inner_y = index == 0 ? y : y + boundary_pad;
    float inner_width = index == 0 ? boundary->width : boundary->width - boundary_pad * 2.0f;
    float row_top = inner_y;
    size_t start = 0;
    boundary->x = x;
    boundary->y = y;
    while (start < boundary->members.len) {
        size_t end = start + 3 < boundary->members.len ? start + 3 : boundary->members.len;
        float row_width = 0.0f, row_height = 0.0f, cursor;
        size_t i;
        for (i = start; i < end; i++) {
            C4Member m = TINTA_VEC_AT(C4Member, boundary->members, i);
            float w = m.is_element ? TINTA_VEC_AT(C4Element, *elements, m.index).width
                                   : TINTA_VEC_AT(C4Boundary, *boundaries, m.index).width;
            float h = m.is_element ? TINTA_VEC_AT(C4Element, *elements, m.index).height
                                   : TINTA_VEC_AT(C4Boundary, *boundaries, m.index).height;
            row_width += w + member_gap_x;
            row_height = maxf(row_height, h);
        }
        row_width -= member_gap_x;
        cursor = inner_x + (inner_width - row_width) * 0.5f;
        for (i = start; i < end; i++) {
            C4Member m = TINTA_VEC_AT(C4Member, boundary->members, i);
            float w = m.is_element ? TINTA_VEC_AT(C4Element, *elements, m.index).width
                                   : TINTA_VEC_AT(C4Boundary, *boundaries, m.index).width;
            float h = m.is_element ? TINTA_VEC_AT(C4Element, *elements, m.index).height
                                   : TINTA_VEC_AT(C4Boundary, *boundaries, m.index).height;
            float member_y = row_top + (row_height - h) * 0.5f;
            if (m.is_element) {
                TINTA_VEC_AT(C4Element, *elements, m.index).x = cursor;
                TINTA_VEC_AT(C4Element, *elements, m.index).y = member_y;
            } else {
                c4_place_boundary(elements, boundaries, m.index, cursor, member_y, member_gap_x,
                                  member_gap_y, boundary_pad);
            }
            cursor += w + member_gap_x;
        }
        row_top += row_height + member_gap_y;
        start = end;
    }
}

static TintaMermaidBuilt build_c4(const char *source, size_t length,
                                  TintaMermaidMeasureFn measure, void *ctx, float scale) {
    ExtBuilder b;
    TintaVec lines, elements, boundaries, rels, stack;
    char *title = NULL;
    bool saw_header = false;
    size_t i;
    TintaMermaidTextStyle label_style = style_make(0.95f, true, false, false);
    TintaMermaidTextStyle techn_style = style_make(0.75f, false, true, false);
    TintaMermaidTextStyle descr_style = style_make(0.8f, false, false, false);
    float element_width, wrap, member_gap_x, member_gap_y, boundary_pad, boundary_label_space;
    float top, diagram_width, bottom = 0.0f;
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&elements, sizeof(C4Element));
    tinta_vec_init(&boundaries, sizeof(C4Boundary));
    tinta_vec_init(&rels, sizeof(C4Rel));
    tinta_vec_init(&stack, sizeof(size_t));
    {
        C4Boundary root;
        size_t zero = 0;
        memset(&root, 0, sizeof(root));
        root.parent = SIZE_MAX;
        tinta_vec_init(&root.members, sizeof(C4Member));
        tinta_vec_push(&boundaries, &root);
        tinta_vec_push(&stack, &zero);
    }
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest, word, tail;
        char lower[64];
        bool opens_scope = false;
        TintaVec args;
        bool has_args;
        if (!saw_header) {
            saw_header = true;
            continue;
        }
        if (view_eq_text(line, "}")) {
            if (stack.len <= 1) {
                builder_fail(&b, "Unmatched }");
                goto done;
            }
            stack.len--;
            continue;
        }
        if (starts_with_word(line, "title", &rest)) {
            free(title);
            title = clean_label(rest);
            continue;
        }
        word = c4_keyword(line);
        keyword_lower(word, lower, sizeof(lower));
        tail = view_after(line, word.len);
        if (strncmp(lower, "update", 6) == 0 || strncmp(lower, "show_", 5) == 0 ||
            strcmp(lower, "show_legend") == 0 || strncmp(lower, "layout", 6) == 0)
            continue;
        {
            View scope = trim_view(tail);
            if (scope.len && scope.data[scope.len - 1] == '{') opens_scope = true;
        }
        has_args = split_args(tail, &args);
        if (strcmp(lower, "boundary") == 0 || strcmp(lower, "enterprise_boundary") == 0 ||
            strcmp(lower, "system_boundary") == 0 || strcmp(lower, "container_boundary") == 0 ||
            strcmp(lower, "deployment_node") == 0 || strcmp(lower, "node") == 0 ||
            strcmp(lower, "node_l") == 0 || strcmp(lower, "node_r") == 0) {
            C4Boundary boundary;
            C4Member member;
            size_t parent, idx;
            if (!has_args || args.len < 2) {
                if (has_args) free_string_vec(&args);
                builder_fail(&b, "Bad boundary");
                goto done;
            }
            memset(&boundary, 0, sizeof(boundary));
            tinta_vec_init(&boundary.members, sizeof(C4Member));
            boundary.label = clean_label(view_text(TINTA_VEC_AT(char *, args, 1)));
            if (strcmp(lower, "enterprise_boundary") == 0) boundary.type = dup_cstr("enterprise");
            else if (strcmp(lower, "system_boundary") == 0) boundary.type = dup_cstr("system");
            else if (strcmp(lower, "container_boundary") == 0) boundary.type = dup_cstr("container");
            else if (strcmp(lower, "deployment_node") == 0 || strcmp(lower, "node") == 0 ||
                     strcmp(lower, "node_l") == 0 || strcmp(lower, "node_r") == 0)
                boundary.type = args.len > 2 ? dup_cstr(TINTA_VEC_AT(char *, args, 2))
                                             : dup_cstr("node");
            else if (args.len > 2)
                boundary.type = dup_cstr(TINTA_VEC_AT(char *, args, 2));
            parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
            boundary.parent = parent;
            tinta_vec_push(&boundaries, &boundary);
            idx = boundaries.len - 1;
            member.is_element = false;
            member.index = idx;
            tinta_vec_push(&TINTA_VEC_AT(C4Boundary, boundaries, parent).members, &member);
            tinta_vec_push(&stack, &idx);
            if (!opens_scope) stack.len--;
            free_string_vec(&args);
            continue;
        }
        if (strncmp(lower, "rel", 3) == 0 || strncmp(lower, "birel", 5) == 0) {
            C4Rel rel;
            if (!has_args || args.len < 3) {
                if (has_args) free_string_vec(&args);
                builder_fail(&b, "Bad relation");
                goto done;
            }
            memset(&rel, 0, sizeof(rel));
            rel.from = dup_cstr(TINTA_VEC_AT(char *, args, 0));
            rel.to = dup_cstr(TINTA_VEC_AT(char *, args, 1));
            rel.label = clean_label(view_text(TINTA_VEC_AT(char *, args, 2)));
            if (args.len > 3) rel.techn = clean_label(view_text(TINTA_VEC_AT(char *, args, 3)));
            rel.bidirectional = strncmp(lower, "birel", 5) == 0;
            tinta_vec_push(&rels, &rel);
            free_string_vec(&args);
            continue;
        }
        {
            C4Element element;
            C4Member member;
            size_t parent;
            bool is_element = true;
            memset(&element, 0, sizeof(element));
            if (strncmp(lower, "person", 6) == 0) element.kind = C4_PERSON;
            else if (strncmp(lower, "systemdb", 8) == 0) {
                element.kind = C4_SYSTEM;
                element.db = true;
            } else if (strncmp(lower, "systemqueue", 11) == 0) {
                element.kind = C4_SYSTEM;
                element.queue = true;
            } else if (strncmp(lower, "system", 6) == 0) element.kind = C4_SYSTEM;
            else if (strncmp(lower, "containerdb", 11) == 0) {
                element.kind = C4_CONTAINER;
                element.db = true;
            } else if (strncmp(lower, "containerqueue", 14) == 0) {
                element.kind = C4_CONTAINER;
                element.queue = true;
            } else if (strncmp(lower, "container", 9) == 0) element.kind = C4_CONTAINER;
            else if (strncmp(lower, "componentdb", 11) == 0) {
                element.kind = C4_COMPONENT;
                element.db = true;
            } else if (strncmp(lower, "componentqueue", 14) == 0) {
                element.kind = C4_COMPONENT;
                element.queue = true;
            } else if (strncmp(lower, "component", 9) == 0) element.kind = C4_COMPONENT;
            else is_element = false;
            if (!is_element) {
                if (has_args) free_string_vec(&args);
                builder_fail(&b, "Unsupported C4 statement");
                goto done;
            }
            if (!has_args || args.len < 2) {
                if (has_args) free_string_vec(&args);
                builder_fail(&b, "Bad C4 element");
                goto done;
            }
            element.external = strstr(lower, "_ext") != NULL;
            element.alias = dup_cstr(TINTA_VEC_AT(char *, args, 0));
            element.label = clean_label(view_text(TINTA_VEC_AT(char *, args, 1)));
            if (element.kind == C4_CONTAINER || element.kind == C4_COMPONENT) {
                if (args.len > 2) element.techn = clean_label(view_text(TINTA_VEC_AT(char *, args, 2)));
                if (args.len > 3) element.descr = clean_label(view_text(TINTA_VEC_AT(char *, args, 3)));
            } else if (args.len > 2) {
                element.descr = clean_label(view_text(TINTA_VEC_AT(char *, args, 2)));
            }
            if (!check_item_limit(&b, elements.len + 1) || !tinta_vec_push(&elements, &element)) {
                free(element.alias);
                free(element.label);
                free(element.techn);
                free(element.descr);
                free_string_vec(&args);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            parent = TINTA_VEC_AT(size_t, stack, stack.len - 1);
            member.is_element = true;
            member.index = elements.len - 1;
            tinta_vec_push(&TINTA_VEC_AT(C4Boundary, boundaries, parent).members, &member);
            free_string_vec(&args);
        }
    }
    if (!elements.len) {
        builder_fail(&b, "Empty C4 diagram");
        goto done;
    }
    element_width = 200.0f * b.scale;
    wrap = element_width - 24.0f * b.scale;
    for (i = 0; i < elements.len; i++) {
        C4Element *e = TINTA_VEC_PTR(C4Element, elements, i);
        float height = 14.0f * b.scale;
        if (e->kind == C4_PERSON) height += 28.0f * b.scale;
        if (e->db) height += 10.0f * b.scale;
        height += measure_text(&b, e->label ? e->label : "", &label_style, wrap).h;
        if (e->techn && e->techn[0]) {
            char *t = concat3("[", e->techn, "]");
            height += measure_text(&b, t ? t : "", &techn_style, wrap).h + 2.0f * b.scale;
            free(t);
        }
        if (e->descr && e->descr[0])
            height += measure_text(&b, e->descr, &descr_style, wrap).h + 4.0f * b.scale;
        height += 12.0f * b.scale;
        e->width = element_width;
        e->height = maxf(height, 56.0f * b.scale);
    }
    member_gap_x = 24.0f * b.scale;
    member_gap_y = 26.0f * b.scale;
    boundary_pad = 18.0f * b.scale;
    boundary_label_space = 26.0f * b.scale;
    c4_measure_boundary(&elements, &boundaries, 0, member_gap_x, member_gap_y, boundary_pad,
                        boundary_label_space);
    top = 4.0f * b.scale;
    diagram_width = TINTA_VEC_AT(C4Boundary, boundaries, 0).width;
    if (title && title[0]) {
        TintaMermaidTextStyle title_style = style_make(1.1f, true, false, false);
        TintaMermaidExtSize sz = measure_text(&b, title, &title_style, 0.0f);
        diagram_width = maxf(diagram_width, sz.w);
        if (!emit_text_box(&b, title, &title_style, TINTA_MERMAID_ROLE_TEXT, 0, top,
                           diagram_width, top + sz.h, 0, 0))
            goto done;
        top += sz.h + 14.0f * b.scale;
    }
    c4_place_boundary(&elements, &boundaries, 0,
                      (diagram_width - TINTA_VEC_AT(C4Boundary, boundaries, 0).width) * 0.5f, top,
                      member_gap_x, member_gap_y, boundary_pad);
    for (i = 1; i < boundaries.len; i++) {
        C4Boundary *bnd = TINTA_VEC_PTR(C4Boundary, boundaries, i);
        TintaMermaidTextStyle boundary_style = style_make(0.85f, true, false, false);
        char *text = bnd->type && bnd->type[0] ? concat3(bnd->label, " [", bnd->type) : NULL;
        char *shown;
        TintaMermaidExtSize sz;
        if (text) {
            char *closed = concat3(text, "]", "");
            free(text);
            shown = closed;
        } else {
            shown = dup_cstr(bnd->label ? bnd->label : "");
        }
        sz = measure_text(&b, shown ? shown : "", &boundary_style, bnd->width);
        if (!emit_rect(&b, bnd->x, bnd->y, bnd->x + bnd->width, bnd->y + bnd->height,
                       TINTA_MERMAID_ROLE_NONE, TINTA_MERMAID_ROLE_MUTED, 0, 1.2f * b.scale)) {
            free(shown);
            goto done;
        }
        TINTA_VEC_AT(TintaMermaidPrim, b.prims, b.prims.len - 1).dashed = true;
        if (!emit_text_box(&b, shown, &boundary_style, TINTA_MERMAID_ROLE_MUTED,
                           bnd->x + 8.0f * b.scale, bnd->y + bnd->height - sz.h - 4.0f * b.scale,
                           bnd->x + bnd->width - 8.0f * b.scale, bnd->y + bnd->height - 4.0f * b.scale,
                           -1, 0)) {
            free(shown);
            goto done;
        }
        free(shown);
    }
    for (i = 0; i < rels.len; i++) {
        C4Rel *rel = TINTA_VEC_PTR(C4Rel, rels, i);
        C4Element *from = NULL, *to = NULL;
        size_t e;
        float fx, fy, tx, ty;
        TintaMermaidExtPoint start, endp;
        for (e = 0; e < elements.len; e++) {
            if (from == NULL && TINTA_VEC_AT(C4Element, elements, e).alias &&
                strcmp(TINTA_VEC_AT(C4Element, elements, e).alias, rel->from) == 0)
                from = TINTA_VEC_PTR(C4Element, elements, e);
            if (to == NULL && TINTA_VEC_AT(C4Element, elements, e).alias &&
                strcmp(TINTA_VEC_AT(C4Element, elements, e).alias, rel->to) == 0)
                to = TINTA_VEC_PTR(C4Element, elements, e);
        }
        if (!from || !to) {
            builder_fail(&b, "Unknown alias in relation");
            goto done;
        }
        fx = from->x + from->width * 0.5f;
        fy = from->y + from->height * 0.5f;
        tx = to->x + to->width * 0.5f;
        ty = to->y + to->height * 0.5f;
        start = clip_to_rect(fx, fy, tx, ty, from->x, from->y, from->x + from->width,
                             from->y + from->height);
        endp = clip_to_rect(tx, ty, fx, fy, to->x, to->y, to->x + to->width, to->y + to->height);
        if (!emit_line(&b, start.x, start.y, endp.x, endp.y, TINTA_MERMAID_ROLE_MUTED, 0,
                       1.3f * b.scale, true, true, false))
            goto done;
        if (rel->bidirectional &&
            !emit_line(&b, endp.x, endp.y, start.x, start.y, TINTA_MERMAID_ROLE_MUTED, 0,
                       1.3f * b.scale, true, true, false))
            goto done;
        if (rel->label && rel->label[0]) {
            TintaMermaidTextStyle rel_style = style_make(0.78f, false, false, false);
            TintaMermaidExtSize sz = measure_text(&b, rel->label, &rel_style, 150.0f * b.scale);
            float chip_w = minf(sz.w, 150.0f * b.scale);
            char *techn_text = NULL;
            TintaMermaidExtSize techn_sz;
            TintaMermaidTextStyle techn_style2 = style_make(0.7f, false, true, false);
            float cx = (start.x + endp.x) * 0.5f;
            float cy = (start.y + endp.y) * 0.5f;
            float chip_h;
            memset(&techn_sz, 0, sizeof(techn_sz));
            if (rel->techn && rel->techn[0]) {
                techn_text = concat3("[", rel->techn, "]");
                techn_sz = measure_text(&b, techn_text ? techn_text : "", &techn_style2,
                                       150.0f * b.scale);
                chip_w = maxf(chip_w, techn_sz.w);
            }
            chip_h = sz.h + techn_sz.h;
            if (!emit_roundrect(&b, cx - chip_w * 0.5f - 5.0f * b.scale,
                                cy - chip_h * 0.5f - 2.0f * b.scale,
                                cx + chip_w * 0.5f + 5.0f * b.scale,
                                cy + chip_h * 0.5f + 2.0f * b.scale, 4.0f * b.scale,
                                TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_MUTED, 0,
                                1.0f * b.scale) ||
                !emit_text_box(&b, rel->label, &rel_style, TINTA_MERMAID_ROLE_TEXT,
                               cx - chip_w * 0.5f, cy - chip_h * 0.5f, cx + chip_w * 0.5f,
                               cy - chip_h * 0.5f + sz.h, 0, 0)) {
                free(techn_text);
                goto done;
            }
            if (techn_text &&
                !emit_text_box(&b, techn_text, &techn_style2, TINTA_MERMAID_ROLE_MUTED,
                               cx - chip_w * 0.5f, cy - chip_h * 0.5f + sz.h, cx + chip_w * 0.5f,
                               cy - chip_h * 0.5f + sz.h + techn_sz.h, 0, 0)) {
                free(techn_text);
                goto done;
            }
            free(techn_text);
        }
    }
    for (i = 0; i < elements.len; i++) {
        C4Element *e = TINTA_VEC_PTR(C4Element, elements, i);
        C4Colors colors = c4_palette(e);
        float text_top, text_left = e->x + 12.0f * b.scale;
        float text_right = e->x + e->width - 12.0f * b.scale;
        TintaMermaidExtSize label_sz;
        if (e->db) {
            TintaMermaidPrim paint = prim_zero();
            paint.fill = TINTA_MERMAID_ROLE_CUSTOM;
            paint.custom_r = colors.bg_r;
            paint.custom_g = colors.bg_g;
            paint.custom_b = colors.bg_b;
            paint.stroke = TINTA_MERMAID_ROLE_NONE;
            if (!emit_cylinder(&b, &paint, e->x, e->y, e->x + e->width, e->y + e->height,
                               14.0f * b.scale))
                goto done;
        } else if (!emit_roundrect(&b, e->x, e->y, e->x + e->width, e->y + e->height,
                                   e->queue ? e->height * 0.5f : 8.0f * b.scale,
                                   TINTA_MERMAID_ROLE_CUSTOM, TINTA_MERMAID_ROLE_NONE, 0,
                                   0.0f)) {
            goto done;
        }
        if (!e->db) {
            TintaMermaidPrim *box = TINTA_VEC_PTR(TintaMermaidPrim, b.prims, b.prims.len - 1);
            box->custom_r = colors.bg_r;
            box->custom_g = colors.bg_g;
            box->custom_b = colors.bg_b;
            box->custom_a = 1.0f;
        }
        if (e->kind == C4_PERSON) {
            float cx = e->x + e->width * 0.5f;
            float glyph_top = e->y + 7.0f * b.scale;
            TintaMermaidPrim shoulders = prim_zero();
            TintaMermaidPrim head = prim_zero();
            shoulders.type = TINTA_MERMAID_PRIM_SLICE;
            shoulders.x1 = cx;
            shoulders.y1 = glyph_top + 24.0f * b.scale;
            shoulders.radius = 10.0f * b.scale;
            shoulders.a0 = EXT_PI;
            shoulders.a1 = EXT_PI * 2.0f;
            shoulders.fill = TINTA_MERMAID_ROLE_CUSTOM;
            shoulders.custom_r = colors.fg_r;
            shoulders.custom_g = colors.fg_g;
            shoulders.custom_b = colors.fg_b;
            if (!push_prim(&b, &shoulders)) goto done;
            head.type = TINTA_MERMAID_PRIM_ELLIPSE;
            head.x1 = cx - 6.0f * b.scale;
            head.y1 = glyph_top;
            head.x2 = cx + 6.0f * b.scale;
            head.y2 = glyph_top + 12.0f * b.scale;
            head.fill = TINTA_MERMAID_ROLE_CUSTOM;
            head.custom_r = colors.fg_r;
            head.custom_g = colors.fg_g;
            head.custom_b = colors.fg_b;
            if (!push_prim(&b, &head)) goto done;
        }
        text_top = e->y + (e->db ? 20.0f : e->kind == C4_PERSON ? 34.0f : 8.0f) * b.scale;
        label_sz = measure_text(&b, e->label ? e->label : "", &label_style, wrap);
        {
            TintaMermaidPrim text = prim_zero();
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = label_style;
            text.fill = TINTA_MERMAID_ROLE_CUSTOM;
            text.custom_r = colors.fg_r;
            text.custom_g = colors.fg_g;
            text.custom_b = colors.fg_b;
            text.x1 = text_left;
            text.y1 = text_top;
            text.x2 = text_right;
            text.y2 = text_top + label_sz.h;
            if (!prim_set_text(&text, e->label) || !push_prim(&b, &text)) goto done;
            text_top += label_sz.h;
        }
        if (e->techn && e->techn[0]) {
            char *t = concat3("[", e->techn, "]");
            TintaMermaidExtSize sz = measure_text(&b, t ? t : "", &techn_style, wrap);
            TintaMermaidPrim text = prim_zero();
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = techn_style;
            text.fill = TINTA_MERMAID_ROLE_CUSTOM;
            text.custom_r = colors.bg_r * 0.30f + colors.fg_r * 0.70f;
            text.custom_g = colors.bg_g * 0.30f + colors.fg_g * 0.70f;
            text.custom_b = colors.bg_b * 0.30f + colors.fg_b * 0.70f;
            text.x1 = text_left;
            text.y1 = text_top + 2.0f * b.scale;
            text.x2 = text_right;
            text.y2 = text_top + 2.0f * b.scale + sz.h;
            if (!prim_set_text(&text, t) || !push_prim(&b, &text)) {
                free(t);
                goto done;
            }
            free(t);
            text_top += sz.h + 2.0f * b.scale;
        }
        if (e->descr && e->descr[0]) {
            TintaMermaidExtSize sz = measure_text(&b, e->descr, &descr_style, wrap);
            TintaMermaidPrim text = prim_zero();
            text.type = TINTA_MERMAID_PRIM_TEXT;
            text.style = descr_style;
            text.fill = TINTA_MERMAID_ROLE_CUSTOM;
            text.custom_r = colors.bg_r * 0.22f + colors.fg_r * 0.78f;
            text.custom_g = colors.bg_g * 0.22f + colors.fg_g * 0.78f;
            text.custom_b = colors.bg_b * 0.22f + colors.fg_b * 0.78f;
            text.x1 = text_left;
            text.y1 = text_top + 4.0f * b.scale;
            text.x2 = text_right;
            text.y2 = text_top + 4.0f * b.scale + sz.h;
            if (!prim_set_text(&text, e->descr) || !push_prim(&b, &text)) goto done;
        }
    }
    for (i = 0; i < elements.len; i++)
        bottom = maxf(bottom, TINTA_VEC_AT(C4Element, elements, i).y +
                                  TINTA_VEC_AT(C4Element, elements, i).height);
    for (i = 0; i < boundaries.len; i++)
        bottom = maxf(bottom, TINTA_VEC_AT(C4Boundary, boundaries, i).y +
                                  TINTA_VEC_AT(C4Boundary, boundaries, i).height);
    built = builder_finish(&b, diagram_width, bottom + 8.0f * b.scale);
    normalize_left(&built);
    free(title);
    c4_elements_destroy(&elements);
    c4_boundaries_destroy(&boundaries);
    c4_rels_destroy(&rels);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&lines);
    return built;
done:
    free(title);
    c4_elements_destroy(&elements);
    c4_boundaries_destroy(&boundaries);
    c4_rels_destroy(&rels);
    tinta_vec_destroy(&stack);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

typedef struct ArchNode {
    char *id;
    char *icon;
    char *label;
    char *group;
    bool junction, placed;
    int grid_x, grid_y;
    float x, y;
} ArchNode;

typedef struct ArchGroup {
    char *id;
    char *icon;
    char *label;
    char *parent;
} ArchGroup;

typedef struct ArchEdge {
    char *from;
    char *to;
    char from_side, to_side;
    bool arrow_from, arrow_to;
} ArchEdge;

static void parse_arch_entity(View spec, char **id, char **icon, char **label) {
    size_t paren = find_char(spec, '(', 0);
    size_t bracket = find_char(spec, '[', 0);
    size_t id_end = spec.len;
    if (paren != SIZE_MAX && paren < id_end) id_end = paren;
    if (bracket != SIZE_MAX && bracket < id_end) id_end = bracket;
    *id = dup_view(trim_view(view_substr(spec, 0, id_end)));
    if (paren != SIZE_MAX) {
        size_t close = find_char(spec, ')', paren);
        if (close != SIZE_MAX)
            *icon = dup_view(trim_view(view_substr(spec, paren + 1, close - paren - 1)));
    }
    if (bracket != SIZE_MAX) {
        size_t close = rfind_char(spec, ']');
        if (close != SIZE_MAX && close > bracket)
            *label = clean_label(view_substr(spec, bracket + 1, close - bracket - 1));
    }
    if (!*label) *label = dup_cstr(*id ? *id : "");
}

static ArchNode *arch_find(TintaVec *nodes, View id) {
    size_t i;
    for (i = 0; i < nodes->len; i++)
        if (view_eq_text(id, TINTA_VEC_AT(ArchNode, *nodes, i).id))
            return TINTA_VEC_PTR(ArchNode, *nodes, i);
    return NULL;
}

static TintaMermaidBuilt build_architecture(const char *source, size_t length,
                                            TintaMermaidMeasureFn measure, void *ctx,
                                            float scale) {
    ExtBuilder b;
    TintaVec lines, nodes, groups, edges;
    bool saw_header = false;
    size_t i, pass;
    int min_x, min_y, fallback_y = 0, fallback_x = 0;
    float cell, icon, top, left, right = 0.0f, bottom = 0.0f;
    TintaMermaidTextStyle label_style = style_make(0.85f, false, false, false);
    TintaMermaidTextStyle group_style = style_make(0.85f, true, false, false);
    TintaMermaidBuilt built;
    if (!builder_init(&b, measure, ctx, scale)) return fail_result("Out of memory");
    if (!collect_diagram_lines(source, length, &lines)) {
        builder_fail(&b, "Out of memory");
        return builder_finish(&b, 0, 0);
    }
    tinta_vec_init(&nodes, sizeof(ArchNode));
    tinta_vec_init(&groups, sizeof(ArchGroup));
    tinta_vec_init(&edges, sizeof(ArchEdge));
    if (!lines.len) {
        builder_fail(&b, "Empty diagram");
        goto done;
    }
    for (i = 0; i < lines.len; i++) {
        View line = TINTA_VEC_AT(View, lines, i);
        View rest;
        size_t first_colon;
        if (!saw_header) {
            if (!starts_with_word(line, "architecture-beta", NULL) &&
                !starts_with_word(line, "architecture", NULL)) {
                builder_fail(&b, "Expected architecture header");
                goto done;
            }
            saw_header = true;
            continue;
        }
        if (starts_with_word(line, "group", &rest)) {
            ArchGroup group;
            View spec = rest;
            size_t in_word = rfind_text(rest, " in ");
            memset(&group, 0, sizeof(group));
            if (in_word != SIZE_MAX) {
                group.parent = dup_view(trim_view(view_after(rest, in_word + 4)));
                spec = trim_view(view_substr(rest, 0, in_word));
            }
            parse_arch_entity(spec, &group.id, &group.icon, &group.label);
            tinta_vec_push(&groups, &group);
            continue;
        }
        if (starts_with_word(line, "service", &rest) ||
            starts_with_word(line, "junction", &rest)) {
            ArchNode node;
            View spec = rest;
            size_t in_word = rfind_text(rest, " in ");
            memset(&node, 0, sizeof(node));
            node.junction = line.data[0] == 'j' || line.data[0] == 'J';
            if (in_word != SIZE_MAX) {
                node.group = dup_view(trim_view(view_after(rest, in_word + 4)));
                spec = trim_view(view_substr(rest, 0, in_word));
            }
            parse_arch_entity(spec, &node.id, &node.icon, &node.label);
            if (node.junction) {
                free(node.label);
                node.label = NULL;
            }
            if (!check_item_limit(&b, nodes.len + 1) || !tinta_vec_push(&nodes, &node)) {
                free(node.id);
                free(node.icon);
                free(node.label);
                free(node.group);
                builder_fail(&b, "Out of memory");
                goto done;
            }
            continue;
        }
        first_colon = find_char(line, ':', 0);
        if (first_colon != SIZE_MAX) {
            View left_v = trim_view(view_substr(line, 0, first_colon));
            View remainder = view_after(line, first_colon + 1);
            size_t brace = find_char(left_v, '{', 0);
            if (brace != SIZE_MAX) left_v = view_substr(left_v, 0, brace);
            remainder = trim_view(remainder);
            if (remainder.len) {
                char from_side = (char)toupper((unsigned char)remainder.data[0]);
                View after = trim_view(view_after(remainder, 1));
                bool arrow_from = false, arrow_to = false;
                size_t dash_end = 0;
                if (after.len && after.data[0] == '<') {
                    arrow_from = true;
                    after = trim_view(view_after(after, 1));
                }
                while (dash_end < after.len && after.data[dash_end] == '-') dash_end++;
                if (dash_end >= 2) {
                    after = trim_view(view_after(after, dash_end));
                    if (after.len && after.data[0] == '>') {
                        arrow_to = true;
                        after = trim_view(view_after(after, 1));
                    }
                    {
                        size_t to_colon = find_char(after, ':', 0);
                        if (to_colon == 1) {
                            char to_side = (char)toupper((unsigned char)after.data[0]);
                            View right_v = trim_view(view_after(after, 2));
                            size_t right_brace = find_char(right_v, '{', 0);
                            if (right_brace != SIZE_MAX) right_v = view_substr(right_v, 0, right_brace);
                            if (arch_find(&nodes, left_v) && arch_find(&nodes, right_v) &&
                                strchr("LRTB", from_side) && strchr("LRTB", to_side)) {
                                ArchEdge edge;
                                memset(&edge, 0, sizeof(edge));
                                edge.from = dup_view(left_v);
                                edge.to = dup_view(right_v);
                                edge.from_side = from_side;
                                edge.to_side = to_side;
                                edge.arrow_from = arrow_from;
                                edge.arrow_to = arrow_to;
                                tinta_vec_push(&edges, &edge);
                                continue;
                            }
                        }
                    }
                }
            }
        }
        builder_fail(&b, "Unsupported architecture statement");
        goto done;
    }
    if (!nodes.len) {
        builder_fail(&b, "Empty architecture diagram");
        goto done;
    }
    TINTA_VEC_AT(ArchNode, nodes, 0).placed = true;
    for (pass = 0; pass < nodes.len + edges.len + 1; pass++) {
        bool changed = false;
        for (i = 0; i < edges.len; i++) {
            ArchEdge *edge = TINTA_VEC_PTR(ArchEdge, edges, i);
            ArchNode *from = arch_find(&nodes, view_text(edge->from));
            ArchNode *to = arch_find(&nodes, view_text(edge->to));
            ArchNode *anchor, *free_n;
            char side;
            int dx = 0, dy = 0, gx, gy;
            bool taken;
            if (!from || !to || from->placed == to->placed) continue;
            anchor = from->placed ? from : to;
            free_n = from->placed ? to : from;
            side = from->placed ? edge->from_side : edge->to_side;
            if (side == 'L') { dx = -1; dy = 0; }
            else if (side == 'R') { dx = 1; dy = 0; }
            else if (side == 'T') { dx = 0; dy = -1; }
            else { dx = 0; dy = 1; }
            gx = anchor->grid_x + dx;
            gy = anchor->grid_y + dy;
            do {
                size_t n;
                taken = false;
                for (n = 0; n < nodes.len; n++) {
                    ArchNode *other = TINTA_VEC_PTR(ArchNode, nodes, n);
                    if (other->placed && other->grid_x == gx && other->grid_y == gy) taken = true;
                }
                if (taken) gy++;
            } while (taken);
            free_n->grid_x = gx;
            free_n->grid_y = gy;
            free_n->placed = true;
            changed = true;
        }
        if (!changed) break;
    }
    for (i = 0; i < nodes.len; i++)
        if (TINTA_VEC_AT(ArchNode, nodes, i).placed)
            fallback_y = fallback_y > TINTA_VEC_AT(ArchNode, nodes, i).grid_y + 1
                             ? fallback_y
                             : TINTA_VEC_AT(ArchNode, nodes, i).grid_y + 1;
    for (i = 0; i < nodes.len; i++) {
        ArchNode *n = TINTA_VEC_PTR(ArchNode, nodes, i);
        if (!n->placed) {
            bool taken;
            do {
                size_t k;
                taken = false;
                for (k = 0; k < nodes.len; k++) {
                    ArchNode *other = TINTA_VEC_PTR(ArchNode, nodes, k);
                    if (other->placed && other->grid_x == fallback_x && other->grid_y == fallback_y)
                        taken = true;
                }
                if (taken) fallback_x++;
            } while (taken);
            n->grid_x = fallback_x;
            n->grid_y = fallback_y;
            n->placed = true;
        }
    }
    min_x = TINTA_VEC_AT(ArchNode, nodes, 0).grid_x;
    min_y = TINTA_VEC_AT(ArchNode, nodes, 0).grid_y;
    for (i = 0; i < nodes.len; i++) {
        if (TINTA_VEC_AT(ArchNode, nodes, i).grid_x < min_x)
            min_x = TINTA_VEC_AT(ArchNode, nodes, i).grid_x;
        if (TINTA_VEC_AT(ArchNode, nodes, i).grid_y < min_y)
            min_y = TINTA_VEC_AT(ArchNode, nodes, i).grid_y;
    }
    cell = 120.0f * b.scale;
    icon = 56.0f * b.scale;
    top = 24.0f * b.scale;
    left = 16.0f * b.scale;
    for (i = 0; i < nodes.len; i++) {
        ArchNode *n = TINTA_VEC_PTR(ArchNode, nodes, i);
        n->x = left + (float)(n->grid_x - min_x) * cell + (cell - icon) * 0.5f;
        n->y = top + (float)(n->grid_y - min_y) * cell + 6.0f * b.scale;
    }
    for (i = 0; i < groups.len; i++) {
        ArchGroup *g = TINTA_VEC_PTR(ArchGroup, groups, i);
        float x1 = 1e9f, y1 = 1e9f, x2 = -1e9f, y2 = -1e9f;
        bool any = false;
        size_t n;
        for (n = 0; n < nodes.len; n++) {
            ArchNode *node = TINTA_VEC_PTR(ArchNode, nodes, n);
            const char *gid = node->group;
            while (gid && gid[0]) {
                if (g->id && strcmp(gid, g->id) == 0) {
                    float label_space = node->junction ? 0.0f : 20.0f * b.scale;
                    x1 = minf(x1, node->x - 8.0f * b.scale);
                    y1 = minf(y1, node->y - 8.0f * b.scale);
                    x2 = maxf(x2, node->x + icon + 8.0f * b.scale);
                    y2 = maxf(y2, node->y + icon + label_space + 8.0f * b.scale);
                    any = true;
                    break;
                }
                {
                    size_t p;
                    const char *next = NULL;
                    for (p = 0; p < groups.len; p++) {
                        if (TINTA_VEC_AT(ArchGroup, groups, p).id &&
                            strcmp(TINTA_VEC_AT(ArchGroup, groups, p).id, gid) == 0) {
                            next = TINTA_VEC_AT(ArchGroup, groups, p).parent;
                            break;
                        }
                    }
                    gid = next;
                }
            }
        }
        if (!any) continue;
        if (!emit_roundrect(&b, x1, y1 - 18.0f * b.scale, x2, y2, 8.0f * b.scale,
                            TINTA_MERMAID_ROLE_NONE, TINTA_MERMAID_ROLE_MUTED, 0,
                            1.2f * b.scale))
            goto done;
        TINTA_VEC_AT(TintaMermaidPrim, b.prims, b.prims.len - 1).dashed = true;
        if (!emit_text_box(&b, g->label, &group_style, TINTA_MERMAID_ROLE_MUTED,
                           x1 + 8.0f * b.scale, y1 - 16.0f * b.scale, x2 - 8.0f * b.scale,
                           y1 + 2.0f * b.scale, -1, 0))
            goto done;
    }
    for (i = 0; i < edges.len; i++) {
        ArchEdge *edge = TINTA_VEC_PTR(ArchEdge, edges, i);
        ArchNode *from = arch_find(&nodes, view_text(edge->from));
        ArchNode *to = arch_find(&nodes, view_text(edge->to));
        float x1, y1, x2, y2, half, cx, cy;
        if (!from || !to) continue;
        half = from->junction ? 4.0f * b.scale : icon * 0.5f;
        cx = from->x + icon * 0.5f;
        cy = from->y + icon * 0.5f;
        if (edge->from_side == 'L') { x1 = cx - half; y1 = cy; }
        else if (edge->from_side == 'R') { x1 = cx + half; y1 = cy; }
        else if (edge->from_side == 'T') { x1 = cx; y1 = cy - half; }
        else { x1 = cx; y1 = cy + half; }
        half = to->junction ? 4.0f * b.scale : icon * 0.5f;
        cx = to->x + icon * 0.5f;
        cy = to->y + icon * 0.5f;
        if (edge->to_side == 'L') { x2 = cx - half; y2 = cy; }
        else if (edge->to_side == 'R') { x2 = cx + half; y2 = cy; }
        else if (edge->to_side == 'T') { x2 = cx; y2 = cy - half; }
        else { x2 = cx; y2 = cy + half; }
        if (!emit_line(&b, x1, y1, x2, y2, TINTA_MERMAID_ROLE_MUTED, 0, 1.6f * b.scale, false,
                       edge->arrow_to, false))
            goto done;
        if (edge->arrow_from &&
            !emit_line(&b, x2, y2, x1, y1, TINTA_MERMAID_ROLE_MUTED, 0, 1.6f * b.scale, false,
                       true, false))
            goto done;
    }
    for (i = 0; i < nodes.len; i++) {
        ArchNode *n = TINTA_VEC_PTR(ArchNode, nodes, i);
        float x = n->x, y = n->y;
        char kind[32];
        if (n->junction) {
            if (!emit_ellipse(&b, x + icon * 0.5f - 4.0f * b.scale, y + icon * 0.5f - 4.0f * b.scale,
                              x + icon * 0.5f + 4.0f * b.scale, y + icon * 0.5f + 4.0f * b.scale,
                              TINTA_MERMAID_ROLE_MUTED, TINTA_MERMAID_ROLE_NONE, 0, 0.0f))
                goto done;
            continue;
        }
        keyword_lower(view_text(n->icon ? n->icon : ""), kind, sizeof(kind));
        if (strcmp(kind, "database") == 0 || strcmp(kind, "disk") == 0) {
            TintaMermaidPrim paint = prim_zero();
            float lid_h = icon * (strcmp(kind, "disk") == 0 ? 0.34f : 0.24f);
            float body_top = strcmp(kind, "disk") == 0 ? y + icon * 0.18f : y;
            float body_bottom = y + icon - (strcmp(kind, "disk") == 0 ? icon * 0.18f : 0.0f);
            paint.fill = TINTA_MERMAID_ROLE_FILL;
            paint.stroke = TINTA_MERMAID_ROLE_STROKE;
            paint.stroke_width = 1.6f * b.scale;
            if (!emit_cylinder(&b, &paint, x, body_top, x + icon, body_bottom, lid_h)) goto done;
        } else if (strcmp(kind, "cloud") == 0) {
            TintaMermaidExtPoint pts[30];
            size_t p = 0;
            int a, s;
            struct { float cx, cy, r, a0, a1; } arcs[3] = {
                {0.26f, 0.62f, 0.22f, 3.34f, 4.90f},
                {0.50f, 0.42f, 0.26f, 3.50f, 5.90f},
                {0.74f, 0.62f, 0.22f, 4.55f, 6.10f},
            };
            for (a = 0; a < 3; a++) {
                for (s = 0; s <= 8; s++) {
                    float t = arcs[a].a0 + (arcs[a].a1 - arcs[a].a0) * (float)s / 8.0f;
                    pts[p].x = x + (arcs[a].cx + arcs[a].r * cosf(t)) * icon;
                    pts[p].y = y + (arcs[a].cy + arcs[a].r * sinf(t)) * icon;
                    p++;
                }
            }
            pts[p].x = x + 0.92f * icon;
            pts[p++].y = y + 0.80f * icon;
            pts[p].x = x + 0.08f * icon;
            pts[p++].y = y + 0.80f * icon;
            if (!emit_poly_pts(&b, pts, p, TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE, 0,
                               1.6f * b.scale))
                goto done;
        } else if (strcmp(kind, "internet") == 0) {
            float radius = icon * 0.5f, cx = x + radius, cy = y + radius;
            float offsets[3] = {-0.24f, 0.0f, 0.24f};
            int o;
            if (!emit_ellipse(&b, x, y, x + icon, y + icon, TINTA_MERMAID_ROLE_FILL,
                              TINTA_MERMAID_ROLE_STROKE, 0, 1.6f * b.scale))
                goto done;
            for (o = 0; o < 3; o++) {
                float dy = offsets[o] * icon;
                float half = sqrtf(maxf(0.0f, radius * radius - dy * dy));
                if (!emit_line(&b, cx - half, cy + dy, cx + half, cy + dy,
                               TINTA_MERMAID_ROLE_STROKE, 0, 1.28f * b.scale, false, false,
                               false))
                    goto done;
            }
        } else {
            if (!emit_roundrect(&b, x, y, x + icon, y + icon, 8.0f * b.scale,
                                TINTA_MERMAID_ROLE_FILL, TINTA_MERMAID_ROLE_STROKE, 0,
                                1.6f * b.scale))
                goto done;
            if (strcmp(kind, "server") == 0 || !kind[0]) {
                int s;
                for (s = 1; s <= 2; s++) {
                    if (!emit_line(&b, x + icon * 0.16f, y + icon * (float)s / 3.0f,
                                   x + icon * 0.84f, y + icon * (float)s / 3.0f,
                                   TINTA_MERMAID_ROLE_STROKE, 0, 1.28f * b.scale, false, false,
                                   false))
                        goto done;
                }
                if (!emit_ellipse(&b, x + icon * 0.70f, y + icon * 0.78f, x + icon * 0.78f,
                                  y + icon * 0.86f, TINTA_MERMAID_ROLE_STROKE,
                                  TINTA_MERMAID_ROLE_NONE, 0, 0.0f))
                    goto done;
            }
        }
        if (n->label && n->label[0]) {
            TintaMermaidExtSize sz = measure_text(&b, n->label, &label_style, cell - 8.0f * b.scale);
            if (!emit_text_box(&b, n->label, &label_style, TINTA_MERMAID_ROLE_TEXT,
                               x + icon * 0.5f - cell * 0.5f + 4.0f * b.scale,
                               y + icon + 2.0f * b.scale,
                               x + icon * 0.5f + cell * 0.5f - 4.0f * b.scale,
                               y + icon + 2.0f * b.scale + sz.h, 0, -1))
                goto done;
        }
    }
    for (i = 0; i < b.prims.len; i++) {
        TintaMermaidPrim *p = TINTA_VEC_PTR(TintaMermaidPrim, b.prims, i);
        if (p->type == TINTA_MERMAID_PRIM_POLYGON) {
            size_t q;
            for (q = 0; q < p->pt_count; q++) {
                right = maxf(right, p->pts[q].x);
                bottom = maxf(bottom, p->pts[q].y);
            }
        } else {
            right = maxf(right, maxf(p->x1, p->x2));
            bottom = maxf(bottom, maxf(p->y1, p->y2));
        }
    }
    built = builder_finish(&b, right + 8.0f * b.scale, bottom + 8.0f * b.scale);
    normalize_left(&built);
    for (i = 0; i < nodes.len; i++) {
        ArchNode *n = TINTA_VEC_PTR(ArchNode, nodes, i);
        free(n->id);
        free(n->icon);
        free(n->label);
        free(n->group);
    }
    for (i = 0; i < groups.len; i++) {
        ArchGroup *g = TINTA_VEC_PTR(ArchGroup, groups, i);
        free(g->id);
        free(g->icon);
        free(g->label);
        free(g->parent);
    }
    for (i = 0; i < edges.len; i++) {
        free(TINTA_VEC_AT(ArchEdge, edges, i).from);
        free(TINTA_VEC_AT(ArchEdge, edges, i).to);
    }
    tinta_vec_destroy(&nodes);
    tinta_vec_destroy(&groups);
    tinta_vec_destroy(&edges);
    tinta_vec_destroy(&lines);
    return built;
done:
    for (i = 0; i < nodes.len; i++) {
        ArchNode *n = TINTA_VEC_PTR(ArchNode, nodes, i);
        free(n->id);
        free(n->icon);
        free(n->label);
        free(n->group);
    }
    for (i = 0; i < groups.len; i++) {
        ArchGroup *g = TINTA_VEC_PTR(ArchGroup, groups, i);
        free(g->id);
        free(g->icon);
        free(g->label);
        free(g->parent);
    }
    for (i = 0; i < edges.len; i++) {
        free(TINTA_VEC_AT(ArchEdge, edges, i).from);
        free(TINTA_VEC_AT(ArchEdge, edges, i).to);
    }
    tinta_vec_destroy(&nodes);
    tinta_vec_destroy(&groups);
    tinta_vec_destroy(&edges);
    tinta_vec_destroy(&lines);
    return builder_finish(&b, 0, 0);
}

TintaMermaidExtKind tinta_mermaid_ext_detect(const char *source, size_t length) {
    size_t position = 0;
    if (!source) return TINTA_MERMAID_EXT_NONE;
    while (position <= length) {
        size_t newline = position;
        View line;
        char keyword[64];
        while (newline < length && source[newline] != '\n') newline++;
        line = trim_view(view_make(source + position, newline - position));
        if (line.len && !(line.len >= 2 && line.data[0] == '%' && line.data[1] == '%') &&
            !(line.len >= 3 && line.data[0] == '-' && line.data[1] == '-' &&
              line.data[2] == '-')) {
            View word = first_keyword(line);
            keyword_lower(word, keyword, sizeof(keyword));
            if (strcmp(keyword, "graph") == 0 || strcmp(keyword, "flowchart") == 0)
                return TINTA_MERMAID_EXT_FLOWCHART;
            if (strcmp(keyword, "sequencediagram") == 0) return TINTA_MERMAID_EXT_SEQUENCE;
            if (strcmp(keyword, "classdiagram") == 0 || strcmp(keyword, "classdiagram-v2") == 0)
                return TINTA_MERMAID_EXT_CLASS;
            if (strcmp(keyword, "statediagram") == 0 || strcmp(keyword, "statediagram-v2") == 0)
                return TINTA_MERMAID_EXT_STATE;
            if (strcmp(keyword, "erdiagram") == 0) return TINTA_MERMAID_EXT_ER;
            if (strcmp(keyword, "pie") == 0) return TINTA_MERMAID_EXT_PIE;
            if (strcmp(keyword, "gitgraph") == 0) return TINTA_MERMAID_EXT_GIT;
            if (strcmp(keyword, "gantt") == 0) return TINTA_MERMAID_EXT_GANTT;
            if (strcmp(keyword, "mindmap") == 0) return TINTA_MERMAID_EXT_MINDMAP;
            if (strcmp(keyword, "timeline") == 0) return TINTA_MERMAID_EXT_TIMELINE;
            if (strcmp(keyword, "journey") == 0) return TINTA_MERMAID_EXT_JOURNEY;
            if (strcmp(keyword, "quadrantchart") == 0) return TINTA_MERMAID_EXT_QUADRANT;
            if (strcmp(keyword, "xychart") == 0 || strcmp(keyword, "xychart-beta") == 0)
                return TINTA_MERMAID_EXT_XY;
            if (strcmp(keyword, "packet") == 0 || strcmp(keyword, "packet-beta") == 0)
                return TINTA_MERMAID_EXT_PACKET;
            if (strcmp(keyword, "kanban") == 0) return TINTA_MERMAID_EXT_KANBAN;
            if (strcmp(keyword, "requirementdiagram") == 0) return TINTA_MERMAID_EXT_REQUIREMENT;
            if (strncmp(keyword, "c4", 2) == 0 &&
                (strcmp(keyword, "c4context") == 0 || strcmp(keyword, "c4container") == 0 ||
                 strcmp(keyword, "c4component") == 0 || strcmp(keyword, "c4dynamic") == 0 ||
                 strcmp(keyword, "c4deployment") == 0))
                return TINTA_MERMAID_EXT_C4;
            if (strcmp(keyword, "architecture") == 0 ||
                strcmp(keyword, "architecture-beta") == 0)
                return TINTA_MERMAID_EXT_ARCHITECTURE;
            if (strcmp(keyword, "block") == 0 || strcmp(keyword, "block-beta") == 0)
                return TINTA_MERMAID_EXT_BLOCK;
            if (strcmp(keyword, "radar") == 0 || strcmp(keyword, "radar-beta") == 0)
                return TINTA_MERMAID_EXT_RADAR;
            if (strcmp(keyword, "sankey") == 0 || strcmp(keyword, "sankey-beta") == 0)
                return TINTA_MERMAID_EXT_SANKEY;
            if (strcmp(keyword, "treemap") == 0 || strcmp(keyword, "treemap-beta") == 0)
                return TINTA_MERMAID_EXT_TREEMAP;
            return TINTA_MERMAID_EXT_NONE;
        }
        if (newline == length) break;
        position = newline + 1;
    }
    return TINTA_MERMAID_EXT_NONE;
}

TintaMermaidBuilt tinta_mermaid_ext_build(
    TintaMermaidExtKind kind, const char *source, size_t length,
    TintaMermaidMeasureFn measure, void *measure_ctx, float scale) {
    if (!source) return fail_result("Empty diagram");
    switch (kind) {
        case TINTA_MERMAID_EXT_SEQUENCE:
            return build_sequence(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_PIE:
            return build_pie(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_STATE:
            return build_state(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_CLASS:
            return build_class(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_ER:
            return build_er(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_GIT:
            return build_git(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_GANTT:
            return build_gantt(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_MINDMAP:
            return build_mindmap(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_TIMELINE:
            return build_timeline(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_JOURNEY:
            return build_journey(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_QUADRANT:
            return build_quadrant(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_XY:
            return build_xy(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_PACKET:
            return build_packet(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_KANBAN:
            return build_kanban(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_TREEMAP:
            return build_treemap(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_RADAR:
            return build_radar(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_SANKEY:
            return build_sankey(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_BLOCK:
            return build_block(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_REQUIREMENT:
            return build_requirement(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_C4:
            return build_c4(source, length, measure, measure_ctx, scale);
        case TINTA_MERMAID_EXT_ARCHITECTURE:
            return build_architecture(source, length, measure, measure_ctx, scale);
        default:
            break;
    }
    return fail_result("Unsupported diagram kind");
}

void tinta_mermaid_built_destroy(TintaMermaidBuilt *built) {
    if (!built) return;
    prims_destroy(built->prims, built->prim_count);
    free(built->error);
    memset(built, 0, sizeof(*built));
}




