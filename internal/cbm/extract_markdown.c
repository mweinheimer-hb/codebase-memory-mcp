/*
 * extract_markdown.c — Markdown Document-level extraction: title derivation
 * and YAML/TOML frontmatter parsing.
 *
 * The vendored tree-sitter-markdown grammar already gives us structurally
 * parsed frontmatter (minus_metadata for `---`, plus_metadata for `+++`) as a
 * document-level child node, present only when the block is well-formed and
 * properly closed — malformed/unterminated frontmatter simply does not
 * produce this node, so there is nothing to detect or recover from here.
 *
 * The frontmatter parser below is deliberately narrow (flat scalars and flat/
 * block string arrays only, no general YAML/TOML semantics) — consistent with
 * the zero-dependency guardrail. Anything it does not understand is left out
 * of the structured object but the frontmatter's raw text is always preserved
 * verbatim so no information is silently dropped.
 */
#include "cbm.h"
#include "arena.h"
#include "helpers.h"
#include "tree_sitter/api.h"
#include "foundation/str_util.h" // cbm_json_escape

#include <stdio.h>
#include <string.h>

enum {
    CBM_MD_FM_MAX_KEYS = 16,
    CBM_MD_FM_MAX_ARRAY_ITEMS = 16,
    CBM_MD_FM_KEY_BUF = 64,
};

typedef struct {
    char key[CBM_MD_FM_KEY_BUF];
    bool is_array;
    const char *scalar; // arena string, unescaped (NULL if is_array)
    const char *items[CBM_MD_FM_MAX_ARRAY_ITEMS];
    int item_count;
} cbm_md_fm_entry_t;

// Find the document's first heading text by scanning its top-level `section`
// children in order (a document with no heading has none; content before the
// first heading, if any, sits in a headingless leading section that this
// skips over). Nested subsections are not descended into — the first heading
// of the whole document is always a direct child of one of the TOP-LEVEL
// sections, by construction of the grammar's nesting.
char *cbm_md_first_heading_text(CBMArena *a, TSNode root, const char *source) {
    uint32_t rc = ts_node_child_count(root);
    for (uint32_t i = 0; i < rc; i++) {
        TSNode child = ts_node_child(root, i);
        if (strcmp(ts_node_type(child), "section") != 0) {
            continue;
        }
        uint32_t cc = ts_node_child_count(child);
        for (uint32_t j = 0; j < cc; j++) {
            TSNode grandchild = ts_node_child(child, j);
            const char *kind = ts_node_type(grandchild);
            if (strcmp(kind, "atx_heading") == 0 || strcmp(kind, "setext_heading") == 0) {
                return cbm_md_heading_name(a, grandchild, kind, source);
            }
        }
    }
    return NULL;
}

// Derive a Document title from a filename when neither frontmatter nor a
// heading supplied one: strip directory components and the extension.
char *cbm_md_title_from_path(CBMArena *a, const char *rel_path) {
    if (!rel_path) {
        return NULL;
    }
    const char *base = strrchr(rel_path, '/');
    base = base ? base + 1 : rel_path;
    const char *dot = strrchr(base, '.');
    size_t len = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    return len > 0 ? cbm_arena_strndup(a, base, len) : NULL;
}

// Trim leading/trailing ASCII whitespace in place; returns the (possibly
// advanced) start of the trimmed span.
static char *md_trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
    return s;
}

// Strip one layer of matching quotes ('...'/"...") if present.
static char *md_unquote(char *s) {
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        return s + 1;
    }
    return s;
}

// Consume a `key:\n  - item\n  - item\n` block list starting at *p_inout
// (a line already confirmed to have an empty scalar value). Advances
// *p_inout past the consumed list-item lines; leaves it untouched at the
// first line that is not a list item (a non-list-item line is never
// consumed/mutated, so the caller's normal line loop still sees it intact).
static void md_consume_block_list(CBMArena *a, char **p_inout, cbm_md_fm_entry_t *e) {
    char *p = *p_inout;
    while (p && *p) {
        const char *scan = p;
        while (*scan == ' ' || *scan == '\t') {
            scan++;
        }
        /* A real list marker is "-" followed by a space (YAML `- item`) —
         * require that exactly, so a bare "---"/"----" closing fence line
         * (which also starts with '-') is correctly left un-consumed. */
        if (scan[0] != '-' || scan[1] != ' ') {
            break; // not a list item — do not consume this line
        }
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *line = md_trim(p);
        char *item = md_trim(line + 1); // skip the leading '-'
        if (e->item_count < CBM_MD_FM_MAX_ARRAY_ITEMS) {
            e->items[e->item_count++] = cbm_arena_strdup(a, md_unquote(item));
        }
        p = nl ? nl + 1 : NULL;
    }
    *p_inout = p;
}

// Parse a `[a, b, c]` flow list on a single line (must close on the same
// line — a flow list spanning multiple lines is not supported).
static void md_parse_flow_list(CBMArena *a, char *value, cbm_md_fm_entry_t *e) {
    size_t vlen = strlen(value);
    if (vlen < 2 || value[vlen - 1] != ']') {
        return; // unterminated on this line — leave the entry empty
    }
    value[vlen - 1] = '\0';
    char *inner = value + 1;
    char *saveptr = NULL;
    char *item = strtok_r(inner, ",", &saveptr);
    while (item && e->item_count < CBM_MD_FM_MAX_ARRAY_ITEMS) {
        e->items[e->item_count++] = cbm_arena_strdup(a, md_unquote(md_trim(item)));
        item = strtok_r(NULL, ",", &saveptr);
    }
}

// Serialize the parsed entries plus the always-present verbatim "raw" field
// into one JSON object string.
static char *md_serialize_frontmatter(CBMArena *a, cbm_md_fm_entry_t *entries, int entry_count,
                                      const char *raw_text) {
    enum { CBM_MD_FM_JSON_BUF = 4096 };
    char *buf = cbm_arena_alloc(a, CBM_MD_FM_JSON_BUF);
    if (!buf) {
        return NULL;
    }
    char esc[CBM_MD_FM_JSON_BUF];
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "{");
    for (int i = 0; i < entry_count && pos < CBM_MD_FM_JSON_BUF - 1; i++) {
        cbm_md_fm_entry_t *e = &entries[i];
        cbm_json_escape(esc, sizeof(esc), e->key);
        pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "%s\"%s\":", i > 0 ? "," : "",
                                esc);
        if (e->is_array) {
            pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "[");
            for (int j = 0; j < e->item_count && pos < CBM_MD_FM_JSON_BUF - 1; j++) {
                cbm_json_escape(esc, sizeof(esc), e->items[j]);
                pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "%s\"%s\"",
                                        j > 0 ? "," : "", esc);
            }
            pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "]");
        } else {
            cbm_json_escape(esc, sizeof(esc), e->scalar ? e->scalar : "");
            pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "\"%s\"", esc);
        }
    }
    if (raw_text && pos < CBM_MD_FM_JSON_BUF - 1) {
        cbm_json_escape(esc, sizeof(esc), raw_text);
        pos += (size_t)snprintf(buf + pos, CBM_MD_FM_JSON_BUF - pos, "%s\"raw\":\"%s\"",
                                entry_count > 0 ? "," : "", esc);
    }
    if (pos < CBM_MD_FM_JSON_BUF - 1) {
        buf[pos++] = '}';
    }
    buf[pos < CBM_MD_FM_JSON_BUF ? pos : CBM_MD_FM_JSON_BUF - 1] = '\0';
    return buf;
}

char *cbm_md_frontmatter_json(CBMArena *a, TSNode root, const char *source,
                              const char **out_title) {
    *out_title = NULL;
    TSNode fm = cbm_find_child_by_kind(root, "minus_metadata");
    if (ts_node_is_null(fm)) {
        fm = cbm_find_child_by_kind(root, "plus_metadata");
    }
    if (ts_node_is_null(fm)) {
        return NULL;
    }
    char *raw = cbm_node_text(a, fm, source);
    if (!raw || !raw[0]) {
        return NULL;
    }
    char *mutable_copy = cbm_arena_strdup(a, raw);
    if (!mutable_copy) {
        return NULL;
    }

    cbm_md_fm_entry_t entries[CBM_MD_FM_MAX_KEYS];
    int entry_count = 0;

    char *p = mutable_copy;
    while (p && *p && entry_count < CBM_MD_FM_MAX_KEYS) {
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *line = md_trim(p);
        p = nl ? nl + 1 : NULL;

        char *colon = strchr(line, ':');
        if (!colon || colon == line) {
            continue; // no key:value shape (includes bare --- / +++ fences)
        }
        *colon = '\0';
        char *key = md_trim(line);
        char *value = md_trim(colon + 1);
        if (!key[0]) {
            continue;
        }

        cbm_md_fm_entry_t *e = &entries[entry_count];
        memset(e, 0, sizeof(*e));
        size_t klen = strlen(key);
        if (klen >= sizeof(e->key)) {
            klen = sizeof(e->key) - 1;
        }
        memcpy(e->key, key, klen);
        e->key[klen] = '\0';

        if (value[0] == '[') {
            e->is_array = true;
            md_parse_flow_list(a, value, e);
            entry_count++;
        } else if (!value[0]) {
            e->is_array = true;
            md_consume_block_list(a, &p, e);
            if (e->item_count > 0) {
                entry_count++;
            }
        } else {
            e->scalar = cbm_arena_strdup(a, md_unquote(value));
            entry_count++;
            if (strcmp(e->key, "title") == 0) {
                *out_title = e->scalar;
            }
        }
    }

    return md_serialize_frontmatter(a, entries, entry_count, raw);
}
