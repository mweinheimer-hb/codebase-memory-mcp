# Design: First-class Markdown knowledge

This document covers the addition of **first-class Markdown (`.md`/`.markdown`/`.mdx`)
knowledge** to the graph: parsing docs into `Document`/`Section` nodes, linking them to the
code symbols they describe, and making them queryable through the existing MCP tools.

It is structured as: (1) an architecture map of the parts of the engine this feature touches
(verified against source, not assumed), (2) the design decisions and their rationale, (3) the
schema additions, and (4) the frontmatter cross-linking contract that downstream producers rely
on.

---

## 1. Architecture map

- **The graph is a generic, schemaless property graph.** `nodes(id, project, label, name,
  qualified_name, file_path, start_line, end_line, properties JSON, UNIQUE(project,
  qualified_name))` and `edges(id, project, source_id, target_id, type, properties JSON,
  UNIQUE(source_id, target_id, type))` are defined once in `src/store/store.c` `init_schema()`
  with `CREATE TABLE IF NOT EXISTS`. **New node labels and edge types are just new string values
  in these existing tables**, with structured metadata in the `properties` JSON column (existing
  precedent: `fp`, `sp`, `is_entry_point` on nodes; `url_path`, `confidence` on edges). There is
  no DB-level schema-version/migration machinery, and none is needed — evolution is additive.
- **Ingest pipeline.** File discovery (`src/discover/discover.c`) → language detection
  (`src/discover/language.c`, extension table) → tree-sitter parse + AST extraction
  (`internal/cbm/cbm.c` → `internal/cbm/extract_*.c`, per-language node-type specs in
  `lang_specs.c`) → in-memory graph buffer (`src/graph_buffer/`) → SQLite dump
  (`src/pipeline/pipeline.c`), with a series of post-extraction "predump" passes
  (`src/pipeline/pass_*.c`). New file types plug in at the extraction layer; new cross-linking
  runs as a predump pass.
- **`get_graph_schema` is fully dynamic** (`get_schema_impl` in `store.c`): it `GROUP BY`s live
  `nodes.label` / `edges.type` and samples per-label property keys. New labels/types/properties
  appear automatically with no code change there.
- **FTS5** (`nodes_fts`) is contentless and indexes only `name, qualified_name, label,
  file_path` via the `cbm_camel_split` tokenizer, repopulated for every node after each dump.
  It indexes symbol **names only**, never body text, for any language.
- **Semantic search** is a hand-built, dependency-free algorithmic similarity system
  (`src/semantic/semantic.c`) plus a brute-force cosine search over a `node_vectors` table; the
  vendored `nomic` asset is a static token→vector lookup table, not a live model.
- **MCP tools** are a single static `TOOLS[]` array + `strcmp` dispatch chain in
  `src/mcp/mcp.c`. `query_graph` / `trace_path` / structural `search_graph` are generic over
  label/edge-type strings.
- **Team artifact** (`src/pipeline/artifact.c`): `.codebase-memory/graph.db.zst` exported via
  `VACUUM INTO` (dropping structural indexes) + zstd, re-imported through `cbm_store_open_path`.
  Because it copies the whole `nodes`/`edges`/FTS shadow tables, new labels/edges/properties
  ride along with **no `artifact.c` change**.

### Corrections to the original brief

Two assumptions in the originating brief were wrong and are worth recording:

- The brief called for a **schema migration** for existing on-disk graphs. There is no live-DB
  schema versioning to migrate — the tables are generic and additive. The only migration story
  needed is "re-index to surface the new nodes" (see §5, Compatibility).
- The brief described `nomic-embed-code` as a **code-specialised embedding model compiled into
  the binary**, used for semantic vector search. It is actually a static token-vector lookup
  table feeding an algorithmic similarity system — not a live inference path. This is why the
  embedding decision below is framed around *not fabricating prose vectors*, not around loading
  a model.

Markdown was also **not greenfield**: `CBM_LANG_MARKDOWN`, the vendored tree-sitter-markdown
grammar, and flat heading extraction already existed.

---

## 2. Design decisions

### D1 — `Document` label for the per-file node

Every file of every language already gets a generic `Module` node. For Markdown we relabel that
per-file node to **`Document`** (a language-specific override, mirroring the existing
`atx_heading`→`Section` relabel). Chosen over keeping `Module` + an `is_doc` property so that
`query_graph (d:Document)` and `get_graph_schema` show docs as a first-class kind. This changes
the label for `.md` files in already-indexed repos — see Compatibility.

### D2 — Section nesting from the grammar

The vendored grammar already nests heading + body into recursive `section` nodes. We walk that
structure directly and emit `CONTAINS_SECTION` edges by threading each heading's enclosing
Document/Section QN through `CBMDefinition.parent_class` (reusing the `DEFINES_METHOD` pattern).
This also **fixes a latent bug**: headings previously got flat, file-scoped QNs, so same-named
headings at different nesting levels (e.g. `### Added` under every version in a CHANGELOG)
silently collapsed into one node via QN dedup.

### D3 — Markdown QNs carry the extension

`Document`/`Section` QNs derive from the file's module QN, which — like every language — strips
the extension. So `parser.md` and `parser.py` in one directory both computed to `proj.parser`
and the Document node clobbered the code Module node. Markdown module QNs now fold the extension
in as a trailing segment (`parser.md` → `proj.parser.md`). Markdown has no LSP resolver and
emits no calls/usages, so nothing downstream depends on the stripped form.

### D4 — Link extraction by text scan, not a second grammar

Only the block grammar is vendored (no inline grammar), so there are no link AST nodes. We scan
`inline` node text for `[text](dest)` and autolinks `<scheme:…>`. Reference-style links
(`[text][ref]`) are out of scope. Vendoring `tree-sitter-markdown-inline` is a documented future
option if scanner edge cases matter.

### D5 — Retrieval: FTS titles free, prose via `search_code`, semantic off

Heading/Document titles become BM25-searchable the moment `Section`/`Document` nodes exist (the
name-only FTS backfill is label-agnostic) — the only change needed was removing `Section` from
`search_graph`'s BM25 noise-exclusion list. Prose **body** search is served by the existing
`search_code` tool (on-disk grep, already `.md`-capable); adding a `body` column to the
contentless FTS5 table would require dropping and rebuilding it for every row of every language,
for a benefit only docs need — explicitly out of scope.

Semantic vector search stays **off** for docs. Several of the algorithmic signals (API/type
signatures, AST control-flow profile, decorators) are meaningless for prose; feeding them prose
would inject garbage vectors that degrade code-only users' results. If pursued later, the right
approach is per-signal gating of the existing token-statistics signals (TF-IDF, Random Indexing,
proximity), not vendoring a second embedding model — but it must remain opt-in.

### D6 — `index_markdown` config toggle

A new `index_markdown` key (default **true**) in the `cbm_config_t` store, exposed via `config
get/set/list/reset`. Threaded through the pipeline into a single discovery choke point
(`walk_dir_process_file`), so it is honored by every index path — manual `index_repository`,
session auto-index, and watcher reindex. Default-on because a knowledge-graph tool's users almost
always want their docs included; opt-out is more ergonomic than opt-in, and code-only repos are
unaffected regardless (no `.md` files to gate).

### D7 — Property-field reuse over struct growth (implementation note)

Frontmatter JSON and captured code/link refs are stored on Document/Section defs by reusing the
existing (otherwise-NULL-for-these-labels) `CBMDefinition.docstring` and `.receiver` fields
rather than adding new struct fields. This was forced by a **separate, pre-existing latent bug**:
growing `CBMDefinition` or `CBMFileResult` by even a few bytes reproducibly corrupts unrelated
Go/C/C++ LSP resolution (silent wrong results or an ASan crash in `py_lsp.c`), confirmed by
isolation. Field reuse sidesteps it; the underlying struct-size sensitivity is flagged for a
separate investigation and is not caused by this feature.

---

## 3. Schema additions

**Node labels**

| Label | One per | Key properties |
|-------|---------|----------------|
| `Document` | `.md`/`.markdown`/`.mdx` file | `frontmatter` (parsed JSON object), `md_refs`, `pending_links` |
| `Section` | heading + its body | (heading text is the node `name`; nesting via `CONTAINS_SECTION`), `md_refs` |

**Edge types**

| Type | From → To | Meaning |
|------|-----------|---------|
| `CONTAINS_SECTION` | Document/Section → Section | heading-level nesting |
| `DOCUMENTS` | Document/Section → code node | "this doc describes this symbol/file/folder"; carries `source` and, for the co-location heuristic, `confidence: 0.3` |
| `LINKS_TO` | Document/Section → Document/File | an in-repo Markdown link |

All of the above are plain new string values in the existing `nodes`/`edges` tables — **no
`CREATE TABLE` change, no migration, and automatic `get_graph_schema` visibility.**

**Node properties (in the generic `properties` JSON column)**

- `frontmatter` — the parsed YAML (`---`) / TOML (`+++`) block: understood flat scalars and
  string arrays, plus a verbatim `raw` field so nothing is lost.
- `md_refs` — `{"code_fences":[{"lang","content"}], "links":[{"target","text","external"}]}`,
  captured for resolution.
- `pending_links` — unresolved cross-links, `[{"raw_target","strategy","reason"}]`, so broken or
  not-yet-indexed references are queryable and re-attempted on the next incremental index rather
  than dropped.

---

## 4. Frontmatter cross-linking contract

A `Document`'s YAML/TOML frontmatter may declare the code it governs via a `documents:` (or
`describes:`) list. This is the highest-reliability `DOCUMENTS` signal and the contract that
external "capsule" producers should target.

```markdown
---
title: Checkout process
documents:
  - src/checkout/service.py          # a file path (relative to the doc, or repo-absolute with /)
  - myapp.checkout.CheckoutService   # a qualified symbol name
  - process_order                    # a bare symbol name (resolved if unambiguous)
describes:                            # an accepted synonym for documents:
  - src/checkout/config.py
---
```

Resolution (in `src/pipeline/pass_doclinks.c`), in order of reliability:

1. **Explicit frontmatter refs** — resolved as a file path (relative to the doc, then
   repo-relative), then as an exact/project-prefixed qualified name, then as a unique bare
   symbol name. Resolved → `DOCUMENTS` edge with `source: "frontmatter"`.
2. **Markdown links** to in-repo targets → `LINKS_TO`.
3. **Path co-location** (lowest confidence, `confidence: 0.3`): a `README`/`index` documents its
   containing folder; `name.md` documents a sibling `name/` package directory. (A same-stem
   sibling *file* like `parser.md`/`parser.py` is intentionally not linked — the graph's file
   QNs strip the extension, so the two share one File node.)

**Unresolved refs are never dropped** — they are recorded in `pending_links` and re-resolved on a
later incremental index once the target is indexed. Downstream producers can therefore attach a
capsule to a symbol that doesn't exist yet, and the link forms when the code lands.

External URLs are recorded on the doc but never turned into edges (nothing in-repo to resolve).

---

## 5. Compatibility

- **Code-only repositories are unaffected.** They gain zero `Document`/`Section` nodes and zero
  `DOCUMENTS`/`LINKS_TO`/`CONTAINS_SECTION` edges; a regression test asserts this.
- **Repos with `.md` files, already indexed by an older binary:** the per-file node's label
  changes from `Module` to `Document` and headings gain nesting/extension-qualified QNs. There is
  **no forced full reindex and no data loss** — simply re-index (or let the watcher re-index) to
  surface the new representation. Saved queries or dashboards that filtered `.md` files by
  `label = 'Module'` should switch to `label = 'Document'`.
- **Team artifacts** round-trip unchanged: doc nodes/edges/properties live in the same generic
  tables and survive `VACUUM INTO` + zstd (round-trip test included).
