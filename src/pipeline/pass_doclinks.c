/*
 * pass_doclinks.c — Resolve captured markdown references into graph edges.
 *
 * Runs after all files are extracted and every Document/Section node carries
 * its captured references in properties JSON (written by build_def_props from
 * the extraction-time captures — see extract_markdown.c / extract_defs.c):
 *   - Document nodes: "frontmatter":{... "documents":[...] / "describes":[...]}
 *   - Document/Section nodes: "md_refs":{"links":[...],"code_fences":[...]}
 *
 * Resolution tiers, in order of reliability:
 *   1. Explicit frontmatter documents:/describes: (qualified symbol or file
 *      path) -> DOCUMENTS edge (source="frontmatter").
 *   2. Markdown links to in-repo targets -> LINKS_TO edge (source="link").
 *   3. Path co-location (a doc adjacent to / named after a code file, or a
 *      README describing its folder) -> DOCUMENTS edge with an explicit low
 *      confidence:0.3 so consumers can distinguish it from tiers 1-2.
 *
 * Unresolved tier-1/tier-2 references are NOT dropped: they are recorded as a
 * "pending_links" JSON array on the source node, queryable via json_each and
 * re-attempted on the next (incremental) index once the target appears.
 *
 * Fenced-code-block SYMBOL references (tier 2 in the design doc) are captured
 * into "md_refs".code_fences but not yet resolved here — the captured data is
 * preserved for a future resolver; see DESIGN-markdown-knowledge.md.
 */
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/arena.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/compat.h"

#include <yyjson/yyjson.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Co-location is the weakest signal — tag it with an explicit low confidence
 * so downstream consumers can filter it out from explicit (tier-1/2) links. */
#define DOCLINK_COLOCATION_CONF "0.3"

enum { DOCLINK_PATH_BUF = 1024, DOCLINK_MAX_SEGS = 128 };

/* Lexically resolve `target` (a markdown link/path, possibly with `./`,
 * `../`, a leading `/`, or a trailing #anchor/?query) relative to the
 * directory containing `doc_rel`, into a normalized repo-relative path.
 * Purely lexical — no filesystem access. Returns an arena string, or NULL
 * if the path escapes the repo root or is empty. */
static char *doclink_resolve_rel_path(CBMArena *a, const char *doc_rel, const char *target) {
    if (!target || !target[0]) {
        return NULL;
    }
    /* Drop a trailing #anchor or ?query — the target file is what resolves. */
    char clean[DOCLINK_PATH_BUF];
    size_t ci = 0;
    for (const char *p = target; *p && *p != '#' && *p != '?' && ci < sizeof(clean) - 1; p++) {
        clean[ci++] = *p;
    }
    clean[ci] = '\0';
    if (!clean[0]) {
        return NULL; /* pure anchor like "#section" — intra-doc, no file target */
    }

    /* Seed the working buffer with the doc's directory unless the target is
     * repo-absolute (leading '/'). */
    char work[DOCLINK_PATH_BUF];
    work[0] = '\0';
    const char *rel_target = clean;
    if (clean[0] == '/') {
        rel_target = clean + 1; /* repo-absolute */
    } else if (doc_rel) {
        const char *slash = strrchr(doc_rel, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - doc_rel);
            if (dlen >= sizeof(work)) {
                dlen = sizeof(work) - 1;
            }
            memcpy(work, doc_rel, dlen);
            work[dlen] = '\0';
        }
    }

    /* Tokenize seed-dir + target into a segment stack, applying . and .. */
    const char *segs[DOCLINK_MAX_SEGS];
    int nseg = 0;
    char combined[DOCLINK_PATH_BUF * 2];
    snprintf(combined, sizeof(combined), "%s/%s", work, rel_target);

    char *saveptr = NULL;
    for (char *tok = strtok_r(combined, "/", &saveptr); tok;
         tok = strtok_r(NULL, "/", &saveptr)) {
        if (tok[0] == '\0' || strcmp(tok, ".") == 0) {
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            if (nseg > 0) {
                nseg--;
            } else {
                return NULL; /* escapes repo root */
            }
            continue;
        }
        if (nseg < DOCLINK_MAX_SEGS) {
            segs[nseg++] = tok;
        }
    }
    if (nseg == 0) {
        return NULL;
    }

    char out[DOCLINK_PATH_BUF];
    size_t oi = 0;
    for (int i = 0; i < nseg && oi < sizeof(out) - 1; i++) {
        if (i > 0 && oi < sizeof(out) - 1) {
            out[oi++] = '/';
        }
        size_t slen = strlen(segs[i]);
        if (oi + slen >= sizeof(out)) {
            slen = sizeof(out) - 1 - oi;
        }
        memcpy(out + oi, segs[i], slen);
        oi += slen;
    }
    out[oi] = '\0';
    return cbm_arena_strdup(a, out);
}

/* Return the file extension (without the dot) for a repo-relative path if it
 * is a markdown extension, else NULL. Markdown Document QNs carry the
 * extension as a trailing segment (see cbm_extract_file) to avoid colliding
 * with a same-stem code file's module QN. */
static const char *doclink_markdown_ext(const char *rel_path) {
    const char *base = strrchr(rel_path, '/');
    base = base ? base + 1 : rel_path;
    const char *dot = strrchr(base, '.');
    if (!dot || !dot[1]) {
        return NULL;
    }
    const char *ext = dot + 1;
    if (strcmp(ext, "md") == 0 || strcmp(ext, "markdown") == 0 || strcmp(ext, "mdx") == 0) {
        return ext;
    }
    return NULL;
}

/* Resolve a repo-relative file path to the most meaningful graph node for it:
 * prefer the file's Document/Module node so a doc->doc link lands on the target
 * Document, falling back to the bare File node. Markdown Document QNs include
 * the extension segment; code Module QNs strip it — try the right form first. */
static const cbm_gbuf_node_t *doclink_find_node_for_path(cbm_pipeline_ctx_t *ctx,
                                                         const char *rel_path) {
    const char *md_ext = doclink_markdown_ext(rel_path);
    if (md_ext) {
        char *doc_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, md_ext);
        const cbm_gbuf_node_t *n = doc_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, doc_qn) : NULL;
        free(doc_qn);
        if (n) {
            return n;
        }
    }
    char *mod_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, NULL);
    const cbm_gbuf_node_t *node = mod_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, mod_qn) : NULL;
    free(mod_qn);
    if (node) {
        return node;
    }
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");
    node = file_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, file_qn) : NULL;
    free(file_qn);
    return node;
}

/* True if a code-node label is a plausible DOCUMENTS target (a symbol or file
 * a doc could describe), excluding structural/doc labels. */
static bool doclink_is_code_label(const char *label) {
    if (!label) {
        return false;
    }
    static const char *ok[] = {"Function", "Method", "Class",  "Interface", "Enum",
                               "Type",     "Struct", "Module", "Route",     "File",
                               "Variable", NULL};
    for (int i = 0; ok[i]; i++) {
        if (strcmp(label, ok[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Resolve a frontmatter documents:/describes: entry — a qualified symbol name,
 * a bare symbol name, or a (possibly relative) file path — to a graph node.
 * Returns the node, or NULL if unresolved. */
static const cbm_gbuf_node_t *doclink_resolve_ref(cbm_pipeline_ctx_t *ctx, const char *doc_rel,
                                                  const char *ref) {
    if (!ref || !ref[0]) {
        return NULL;
    }
    /* Looks like a path (has a slash or a dot-extension segment)? Try path
     * resolution first. Symbols use '.' as a QN separator too, so only treat a
     * trailing ".ext" (<=5 chars, all alnum) as a file extension signal. */
    bool has_slash = strchr(ref, '/') != NULL;
    const char *dot = strrchr(ref, '.');
    bool looks_ext = false;
    if (dot && dot != ref) {
        size_t elen = strlen(dot + 1);
        looks_ext = elen >= 1 && elen <= 5;
        for (const char *e = dot + 1; *e && looks_ext; e++) {
            if (!((*e >= 'a' && *e <= 'z') || (*e >= 'A' && *e <= 'Z') || (*e >= '0' && *e <= '9'))) {
                looks_ext = false;
            }
        }
    }
    /* Path attempt: resolve relative to the doc, then look up by File/Module QN. */
    if (has_slash || looks_ext) {
        CBMArena tmp;
        cbm_arena_init(&tmp);
        char *rel = doclink_resolve_rel_path(&tmp, doc_rel, ref);
        const cbm_gbuf_node_t *n = rel ? doclink_find_node_for_path(ctx, rel) : NULL;
        cbm_arena_destroy(&tmp);
        if (n) {
            return n;
        }
    }

    /* Symbol attempt: exact QN, then project-prefixed QN. */
    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(ctx->gbuf, ref);
    if (n) {
        return n;
    }
    {
        char qn[DOCLINK_PATH_BUF];
        snprintf(qn, sizeof(qn), "%s.%s", ctx->project_name, ref);
        n = cbm_gbuf_find_by_qn(ctx->gbuf, qn);
        if (n) {
            return n;
        }
    }

    /* Bare-name attempt: unique code-labeled node with this short name. */
    const cbm_gbuf_node_t **matches = NULL;
    int match_count = 0;
    if (cbm_gbuf_find_by_name(ctx->gbuf, ref, &matches, &match_count) == 0 && matches) {
        const cbm_gbuf_node_t *unique = NULL;
        int code_matches = 0;
        for (int i = 0; i < match_count; i++) {
            if (doclink_is_code_label(matches[i]->label)) {
                unique = matches[i];
                code_matches++;
            }
        }
        if (code_matches == 1) {
            return unique;
        }
    }
    return NULL;
}

/* A pending (unresolved) reference to record on the source node. */
typedef struct {
    const char *raw_target; /* arena-owned */
    const char *strategy;   /* static string */
} doclink_pending_t;

/* Write a node's accumulated pending links back into its properties JSON under
 * the "pending_links" key, preserving all existing keys. Re-upserts by QN
 * (in-place update; adds no node). No-op if pending_count == 0. */
static void doclink_flush_pending(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *node,
                                  const doclink_pending_t *pending, int pending_count) {
    if (pending_count == 0) {
        return;
    }
    const char *props = node->properties_json ? node->properties_json : "{}";
    yyjson_doc *idoc = yyjson_read(props, strlen(props), 0);
    yyjson_mut_doc *mdoc = idoc ? yyjson_doc_mut_copy(idoc, NULL) : yyjson_mut_doc_new(NULL);
    if (idoc) {
        yyjson_doc_free(idoc);
    }
    if (!mdoc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_doc_get_root(mdoc);
    if (!root || !yyjson_mut_is_obj(root)) {
        root = yyjson_mut_obj(mdoc);
        yyjson_mut_doc_set_root(mdoc, root);
    }
    yyjson_mut_val *arr = yyjson_mut_arr(mdoc);
    for (int i = 0; i < pending_count; i++) {
        yyjson_mut_val *entry = yyjson_mut_obj(mdoc);
        yyjson_mut_obj_add_strcpy(mdoc, entry, "raw_target", pending[i].raw_target);
        yyjson_mut_obj_add_str(mdoc, entry, "strategy", pending[i].strategy);
        yyjson_mut_obj_add_str(mdoc, entry, "reason", "target_not_found");
        yyjson_mut_arr_add_val(arr, entry);
    }
    yyjson_mut_obj_add_val(mdoc, root, "pending_links", arr);

    char *new_props = yyjson_mut_write(mdoc, 0, NULL);
    if (new_props) {
        cbm_gbuf_upsert_node(ctx->gbuf, node->label, node->name, node->qualified_name,
                             node->file_path, node->start_line, node->end_line, new_props);
        free(new_props);
    }
    yyjson_mut_doc_free(mdoc);
}

/* Resolve one frontmatter refs array (documents:/describes:), emitting a
 * DOCUMENTS edge per resolved entry and accumulating pending entries for the
 * rest. `strategy` labels the pending entry's origin. */
static int doclink_process_ref_array(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *doc_node,
                                     const char *doc_rel, yyjson_val *arr, const char *edge_source,
                                     const char *pending_strategy, CBMArena *a,
                                     doclink_pending_t *pending, int *pending_count,
                                     int pending_cap) {
    if (!arr || !yyjson_is_arr(arr)) {
        return 0;
    }
    int edges = 0;
    size_t idx = 0;
    size_t max = 0;
    yyjson_val *item = NULL;
    yyjson_arr_foreach(arr, idx, max, item) {
        const char *ref = yyjson_get_str(item);
        if (!ref || !ref[0]) {
            continue;
        }
        const cbm_gbuf_node_t *target = doclink_resolve_ref(ctx, doc_rel, ref);
        if (target && target->id != doc_node->id) {
            char props[128];
            snprintf(props, sizeof(props), "{\"source\":\"%s\"}", edge_source);
            cbm_gbuf_insert_edge(ctx->gbuf, doc_node->id, target->id, "DOCUMENTS", props);
            edges++;
        } else if (!target && *pending_count < pending_cap) {
            pending[*pending_count].raw_target = cbm_arena_strdup(a, ref);
            pending[*pending_count].strategy = pending_strategy;
            (*pending_count)++;
        }
    }
    return edges;
}

/* Resolve one node's markdown links (md_refs.links) into LINKS_TO edges,
 * accumulating pending entries for unresolved in-repo targets. External
 * (http/https) links have no in-repo target and are skipped entirely. */
static int doclink_process_links(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *doc_node,
                                 const char *doc_rel, yyjson_val *links, CBMArena *a,
                                 doclink_pending_t *pending, int *pending_count, int pending_cap) {
    if (!links || !yyjson_is_arr(links)) {
        return 0;
    }
    int edges = 0;
    size_t idx = 0;
    size_t max = 0;
    yyjson_val *link = NULL;
    yyjson_arr_foreach(links, idx, max, link) {
        if (!yyjson_is_obj(link)) {
            continue;
        }
        yyjson_val *ext = yyjson_obj_get(link, "external");
        if (ext && yyjson_is_true(ext)) {
            continue; /* external URL — nothing in-repo to resolve */
        }
        const char *target = yyjson_get_str(yyjson_obj_get(link, "target"));
        if (!target || !target[0]) {
            continue;
        }
        CBMArena tmp;
        cbm_arena_init(&tmp);
        char *rel = doclink_resolve_rel_path(&tmp, doc_rel, target);
        const cbm_gbuf_node_t *tgt = rel ? doclink_find_node_for_path(ctx, rel) : NULL;
        cbm_arena_destroy(&tmp);
        if (tgt && tgt->id != doc_node->id) {
            cbm_gbuf_insert_edge(ctx->gbuf, doc_node->id, tgt->id, "LINKS_TO",
                                 "{\"source\":\"markdown_link\"}");
            edges++;
        } else if (!tgt && rel && *pending_count < pending_cap) {
            /* Skip pure intra-doc anchors (rel == NULL already handles those). */
            pending[*pending_count].raw_target = cbm_arena_strdup(a, target);
            pending[*pending_count].strategy = "markdown_link";
            (*pending_count)++;
        }
    }
    return edges;
}

/* Case-insensitive check that a path's basename stem (before the extension) is
 * "readme". */
static bool doclink_is_readme(const char *rel_path) {
    if (!rel_path) {
        return false;
    }
    const char *base = strrchr(rel_path, '/');
    base = base ? base + 1 : rel_path;
    const char *dot = strrchr(base, '.');
    size_t stem_len = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    if (stem_len != 6) {
        return false;
    }
    static const char *rm = "readme";
    for (size_t i = 0; i < 6; i++) {
        char c = base[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != rm[i]) {
            return false;
        }
    }
    return true;
}

/* Return the lowercased stem (basename minus extension) of a path in `out`. */
static void doclink_path_stem(const char *rel_path, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!rel_path) {
        return;
    }
    const char *base = strrchr(rel_path, '/');
    base = base ? base + 1 : rel_path;
    const char *dot = strrchr(base, '.');
    size_t len = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    if (len >= out_sz) {
        len = out_sz - 1;
    }
    for (size_t i = 0; i < len; i++) {
        char c = base[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    out[len] = '\0';
}

/* Path co-location heuristic (tier 3, lowest confidence). For a Document:
 *   - README.<ext> / index.<ext> -> DOCUMENTS edge to its containing Folder.
 *   - otherwise a doc named after a SIBLING FOLDER (auth.md next to an auth/
 *     package directory) -> DOCUMENTS edge to that Folder.
 * The edges carry confidence:0.3 + source:"path_colocation" so they are
 * clearly distinguishable from explicit tier-1/2 links.
 *
 * Note: a same-stem sibling *file* (parser.md next to parser.py) is
 * deliberately NOT handled — the graph's file QN strips the extension, so a
 * .md and a same-stem code file share one File node and cannot be linked as
 * two distinct nodes. Documents describing a whole package (the folder case)
 * are the collision-free, and more common, co-location signal. */
static int doclink_colocation(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *doc_node) {
    if (!doc_node->file_path || !doc_node->file_path[0]) {
        return 0;
    }
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, doc_node->file_path, "__file__");
    const cbm_gbuf_node_t *file_node = file_qn ? cbm_gbuf_find_by_qn(ctx->gbuf, file_qn) : NULL;
    free(file_qn);
    if (!file_node) {
        return 0;
    }

    /* Parent folder: the source of the CONTAINS_FILE edge into this file. */
    const cbm_gbuf_edge_t **in_edges = NULL;
    int in_count = 0;
    if (cbm_gbuf_find_edges_by_target_type(ctx->gbuf, file_node->id, "CONTAINS_FILE", &in_edges,
                                           &in_count) != 0 ||
        in_count == 0) {
        return 0;
    }
    int64_t folder_id = in_edges[0]->source_id;

    char doc_stem[256];
    doclink_path_stem(doc_node->file_path, doc_stem, sizeof(doc_stem));

    /* README / index documents its whole containing folder. */
    if (doclink_is_readme(doc_node->file_path) || strcmp(doc_stem, "index") == 0) {
        cbm_gbuf_insert_edge(ctx->gbuf, doc_node->id, folder_id, "DOCUMENTS",
                             "{\"source\":\"path_colocation\",\"confidence\":" DOCLINK_COLOCATION_CONF
                             "}");
        return 1;
    }

    /* Otherwise, a sibling FOLDER named after the doc (auth.md -> auth/). */
    const cbm_gbuf_edge_t **sub_edges = NULL;
    int sub_count = 0;
    if (cbm_gbuf_find_edges_by_source_type(ctx->gbuf, folder_id, "CONTAINS_FOLDER", &sub_edges,
                                           &sub_count) != 0) {
        return 0;
    }
    for (int i = 0; i < sub_count; i++) {
        const cbm_gbuf_node_t *sub = cbm_gbuf_find_by_id(ctx->gbuf, sub_edges[i]->target_id);
        if (!sub || !sub->name) {
            continue;
        }
        char sub_name[256];
        size_t nl = strlen(sub->name);
        if (nl >= sizeof(sub_name)) {
            nl = sizeof(sub_name) - 1;
        }
        for (size_t j = 0; j < nl; j++) {
            char c = sub->name[j];
            sub_name[j] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        }
        sub_name[nl] = '\0';
        if (doc_stem[0] && strcmp(doc_stem, sub_name) == 0) {
            cbm_gbuf_insert_edge(ctx->gbuf, doc_node->id, sub->id, "DOCUMENTS",
                                 "{\"source\":\"path_colocation\",\"confidence\":"
                                 DOCLINK_COLOCATION_CONF "}");
            return 1;
        }
    }
    return 0;
}

/* Process one Document/Section node: resolve its frontmatter refs, links, and
 * (for Documents) path co-location; flush any unresolved refs to pending. */
static int doclink_process_node(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *node,
                                bool is_document) {
    const char *props = node->properties_json;
    if (!props || !props[0]) {
        return 0;
    }
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    if (!doc) {
        return 0;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *doc_rel = node->file_path;

    enum { DOCLINK_MAX_PENDING = 64 };
    doclink_pending_t pending[DOCLINK_MAX_PENDING];
    int pending_count = 0;
    CBMArena a;
    cbm_arena_init(&a);
    int edges = 0;

    /* Tier 1: frontmatter documents:/describes: (Document nodes only). */
    yyjson_val *fm = root ? yyjson_obj_get(root, "frontmatter") : NULL;
    if (fm && yyjson_is_obj(fm)) {
        edges += doclink_process_ref_array(ctx, node, doc_rel, yyjson_obj_get(fm, "documents"),
                                           "frontmatter", "frontmatter_documents", &a, pending,
                                           &pending_count, DOCLINK_MAX_PENDING);
        edges += doclink_process_ref_array(ctx, node, doc_rel, yyjson_obj_get(fm, "describes"),
                                           "frontmatter", "frontmatter_describes", &a, pending,
                                           &pending_count, DOCLINK_MAX_PENDING);
    }

    /* Tier 2: markdown links. */
    yyjson_val *md_refs = root ? yyjson_obj_get(root, "md_refs") : NULL;
    if (md_refs && yyjson_is_obj(md_refs)) {
        edges += doclink_process_links(ctx, node, doc_rel, yyjson_obj_get(md_refs, "links"), &a,
                                       pending, &pending_count, DOCLINK_MAX_PENDING);
    }

    yyjson_doc_free(doc);

    /* Tier 3: path co-location (per-file — Document nodes only). */
    if (is_document) {
        edges += doclink_colocation(ctx, node);
    }

    doclink_flush_pending(ctx, node, pending, pending_count);
    cbm_arena_destroy(&a);
    return edges;
}

/* Run over all Document and Section nodes. Safe to call in any mode after
 * definitions are complete; a no-op for repos with no markdown. */
int cbm_pipeline_pass_doclinks(cbm_pipeline_ctx_t *ctx) {
    if (!ctx || !ctx->gbuf) {
        return 0;
    }
    int total_edges = 0;
    static const struct {
        const char *label;
        bool is_document;
    } kinds[] = {{"Document", true}, {"Section", false}};

    for (int k = 0; k < 2; k++) {
        const cbm_gbuf_node_t **nodes = NULL;
        int count = 0;
        if (cbm_gbuf_find_by_label(ctx->gbuf, kinds[k].label, &nodes, &count) != 0 || !nodes) {
            continue;
        }
        /* Snapshot the node pointers: doclink_flush_pending re-upserts (which
         * does not move heap-allocated nodes, but may touch the label index),
         * so iterate over a stable local copy. */
        const cbm_gbuf_node_t **snapshot = malloc((size_t)count * sizeof(*snapshot));
        if (!snapshot) {
            continue;
        }
        memcpy(snapshot, nodes, (size_t)count * sizeof(*snapshot));
        for (int i = 0; i < count; i++) {
            total_edges += doclink_process_node(ctx, snapshot[i], kinds[k].is_document);
        }
        free(snapshot);
    }

    char edge_buf[CBM_SZ_16];
    snprintf(edge_buf, sizeof(edge_buf), "%d", total_edges);
    cbm_log_info("pass.done", "pass", "doclinks", "edges", edge_buf);
    return total_edges;
}
