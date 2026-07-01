# Architecture Decision Records

<!--
Managed via the `manage_adr` MCP tool (get/update/sections). This file is the
ADR store the tool reads and writes (`.codebase-memory/adr.md`), authored here
in that same sectioned format. See docs/DESIGN-markdown-knowledge.md for the
full design.
-->

## PURPOSE

Add first-class Markdown (`.md`/`.markdown`/`.mdx`) knowledge to the SQLite-backed code knowledge
graph: parse docs into `Document`/`Section` nodes, link them to the code symbols they describe,
and make them queryable through the existing MCP tools — without changing indexing output for
code-only repositories.

## ARCHITECTURE

Markdown is ingested through the same tree-sitter pipeline as code. Key decisions:

1. **`Document` label** — the generic per-file `Module` node is relabeled `Document` for markdown
   (mirrors the existing `atx_heading`→`Section` relabel), so docs are a first-class, filterable
   kind in `query_graph`/`get_graph_schema`.
2. **Section nesting** — emitted from the vendored grammar's native recursive `section` nodes via
   `CONTAINS_SECTION` edges (threaded through `CBMDefinition.parent_class`). This also fixed a
   latent bug where same-named headings at different nesting levels collapsed into one node.
3. **Markdown QNs fold in the file extension** (`parser.md` → `proj.parser.md`) so a doc never
   collides with a same-stem code file's module QN (which strips the extension).
4. **Links** are extracted by a lightweight text scan of `inline` node text — only the block
   grammar is vendored (no inline grammar); vendoring the inline grammar is a documented future
   option.
5. **Retrieval** — heading/document titles are BM25-searchable via the existing name-only FTS
   (the only change was removing `Section` from `search_graph`'s noise-exclusion list); prose
   body search is served by `search_code`; semantic vector search stays **off** for docs (its
   code-structure signals are meaningless for prose and would degrade code-only users' results).
6. **Code↔doc linking** runs as a predump pass (`pass_doclinks.c`): frontmatter
   `documents:`/`describes:` → `DOCUMENTS`, markdown links → `LINKS_TO`, path co-location
   (README/index → folder; `name.md` → `name/` package) → `DOCUMENTS` with `confidence: 0.3`.
   Unresolved refs are recorded as queryable `pending_links` and re-resolved on the next
   incremental index — never dropped.
7. **`index_markdown` config key** (default true) gates markdown discovery at a single choke
   point honored by all index paths (manual, auto-index, watcher).

Implementation note: frontmatter/ref JSON is stored by reusing the otherwise-unused
`docstring`/`receiver` fields on markdown defs rather than growing `CBMDefinition`/
`CBMFileResult`, because growing those structs reproducibly corrupts unrelated LSP resolution —
a separate, pre-existing struct-size-sensitivity bug, flagged for its own investigation.

## STACK

Pure C11, zero new runtime dependencies. Reuses the already-vendored tree-sitter-markdown
grammar, yyjson, and SQLite. New graph labels/edges/properties are plain string/JSON values in
the existing generic `nodes`/`edges` tables — no schema migration, and they survive the
`VACUUM INTO` + zstd team-artifact round-trip unchanged.

## COMPATIBILITY

Code-only repos are byte-for-byte unaffected (regression-tested). Repos with already-indexed
`.md` files see the per-file node relabel from `Module` to `Document` on the next (incremental)
reindex — no forced full reindex, no data loss; saved queries filtering `.md` by
`label = 'Module'` should switch to `label = 'Document'`.
