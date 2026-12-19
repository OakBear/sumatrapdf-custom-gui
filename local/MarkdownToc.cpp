/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/DirScan.h"
#include "base/File.h"

#include "base/HtmlTags.h"

#include "Settings.h"
#include "AppSettings.h"
#include "Theme.h"
#include "GumboHtmlParser.h"

extern "C" {
#include "cmark-gfm.h"
#include "cmark-gfm-core-extensions.h"
#include "node.h"
}
#include "MarkdownToc.h"

static constexpr SeqStrings kMarkdownExtensions = ".md\0.markdown\0";
static constexpr SeqStrings kHtmlExtensions = ".html\0.htm\0.xhtml\0";

static Str FindFileExt(Str path, SeqStrings extensions) {
    for (Str ext = SeqStrFirst(extensions); ext; ext = SeqStrNext(ext)) {
        if (str::EndsWithI(path, ext)) {
            return ext;
        }
    }
    return {};
}

static void CollectMdInDir(Str dir, bool htmlMode, int depth, StrVec& out) {
    DirIter di(dir);
    di.includeDirs = depth != 0;
    for (DirIterEntry* de : di) {
        if (IsDirectory(de)) {
            CollectMdInDir(de->filePath, htmlMode, depth - 1, out);
        } else if (IsRegularFile(de) && FindFileExt(de->name, htmlMode ? kHtmlExtensions : kMarkdownExtensions)) {
            out.Append(de->filePath);
        }
    }
}

// Collect .md / .markdown (or, in htmlMode, .html / .htm / .xhtml) files under
// baseDir, at most two subdirectory levels deep.
void CollectMarkdownFiles(Str baseDir, Str openedFile, bool htmlMode, StrVec& filesOut) {
    filesOut.Reset();
    if (len(baseDir) == 0) {
        if (openedFile) {
            filesOut.Append(openedFile);
        }
        return;
    }

    constexpr int kMaxTocDirDepth = 2;
    CollectMdInDir(baseDir, htmlMode, kMaxTocDirDepth, filesOut);

    if (openedFile) {
        bool found = false;
        for (Str p : filesOut) {
            if (path::IsSame(p, openedFile)) {
                found = true;
                break;
            }
        }
        if (!found) {
            filesOut.Append(openedFile);
        }
    }

    Sort(&filesOut);
}

static void EnsureCmarkPluginsRegistered() {
    [[maybe_unused]] static const bool registered = [] {
        cmark_gfm_core_extensions_ensure_registered();
        return true;
    }();
}

struct MdFrontMatterEntry {
    Str key;
    Str val;
};

static void AppendHtmlEscaped(str::Builder& out, Str s) {
    for (int i = 0; i < len(s); i++) {
        char c = s.s[i];
        if (c == '&') {
            out.Append(StrL("&amp;"));
        } else if (c == '<') {
            out.Append(StrL("&lt;"));
        } else if (c == '>') {
            out.Append(StrL("&gt;"));
        } else if (c == '"') {
            out.Append(StrL("&quot;"));
        } else {
            out.AppendChar(c);
        }
    }
}

// Parse leading YAML front matter (---\n...\n---) into key/value entries and
// return the remaining markdown body. Leaves normal horizontal rules untouched.
static void ExtractYamlFrontMatter(Str markdown, Str* bodyOut, Vec<MdFrontMatterEntry>* entriesOut, Str* titleOut) {
    *bodyOut = markdown;
    if (len(markdown) == 0) {
        return;
    }
    Str s = markdown;
    if (len(s) >= 3 && (u8)s.s[0] == 0xEF && (u8)s.s[1] == 0xBB && (u8)s.s[2] == 0xBF) {
        s = Str(s.s + 3, len(s) - 3);
    }
    int pos = 0;
    if (len(s) >= 4 && str::StartsWith(s, StrL("---\n"))) {
        pos = 4;
    } else if (len(s) >= 5 && str::StartsWith(s, StrL("---\r\n"))) {
        pos = 5;
    } else {
        return;
    }

    constexpr int kMaxFrontMatterBytes = 16384;
    int limit = std::min(len(s), pos + kMaxFrontMatterBytes);
    int yamlStart = pos;
    int yamlEnd = -1;
    int bodyStart = -1;

    while (pos < limit) {
        int lineStart = pos;
        int lineEnd = pos;
        while (lineEnd < limit && s.s[lineEnd] != '\n' && s.s[lineEnd] != '\r') {
            lineEnd++;
        }
        Str line(s.s + lineStart, lineEnd - lineStart);
        int nextPos = lineEnd;
        if (nextPos < len(s) && s.s[nextPos] == '\r') {
            nextPos++;
        }
        if (nextPos < len(s) && s.s[nextPos] == '\n') {
            nextPos++;
        }
        Str trimmed = line;
        str::TrimWsBoth(trimmed);
        if (str::Eq(trimmed, StrL("---")) || str::Eq(trimmed, StrL("..."))) {
            yamlEnd = lineStart;
            bodyStart = nextPos;
            break;
        }
        pos = nextPos;
    }
    if (yamlEnd < 0 || bodyStart < 0) {
        return;
    }

    *bodyOut = Str(s.s + bodyStart, len(s) - bodyStart);
    if (!entriesOut && !titleOut) {
        return;
    }

    Str yaml(s.s + yamlStart, yamlEnd - yamlStart);
    int cur = 0;
    while (cur < len(yaml)) {
        int ls = cur;
        int le = cur;
        while (le < len(yaml) && yaml.s[le] != '\n' && yaml.s[le] != '\r') {
            le++;
        }
        Str line(yaml.s + ls, le - ls);
        cur = le;
        if (cur < len(yaml) && yaml.s[cur] == '\r') {
            cur++;
        }
        if (cur < len(yaml) && yaml.s[cur] == '\n') {
            cur++;
        }
        Str t = line;
        str::TrimWsBoth(t);
        if (len(t) == 0 || t.s[0] == '#') {
            continue;
        }
        // Simple YAML list item appended to previous key
        if (str::StartsWith(t, StrL("- ")) && entriesOut && len(*entriesOut) > 0) {
            Str item(t.s + 2, len(t) - 2);
            str::TrimWsBoth(item);
            if (len(item) >= 2 && ((item.s[0] == '"' && item.s[len(item) - 1] == '"') ||
                                   (item.s[0] == '\'' && item.s[len(item) - 1] == '\''))) {
                item = Str(item.s + 1, len(item) - 2);
            }
            if (len(item) > 0) {
                MdFrontMatterEntry& prev = (*entriesOut)[len(*entriesOut) - 1];
                if (len(prev.val) > 0) {
                    str::ReplaceWithCopy(&prev.val, fmt("%s, %s", prev.val, item));
                } else {
                    str::ReplaceWithCopy(&prev.val, item);
                }
            }
            continue;
        }
        Str k, v;
        if (!str::CutChar(t, ':', &k, &v)) {
            continue;
        }
        str::TrimWsBoth(k);
        str::TrimWsBoth(v);
        if (len(k) == 0) {
            continue;
        }
        if (len(v) >= 2 && ((v.s[0] == '"' && v.s[len(v) - 1] == '"') ||
                            (v.s[0] == '\'' && v.s[len(v) - 1] == '\''))) {
            v = Str(v.s + 1, len(v) - 2);
        }
        if (titleOut && str::EqI(k, StrL("title")) && len(v) > 0) {
            str::ReplaceWithCopy(titleOut, v);
        }
        if (entriesOut) {
            VecAppend(*entriesOut, MdFrontMatterEntry{str::Dup(k), str::Dup(v)});
        }
    }
}

TempStr MarkdownExtractTitleTemp(Str markdown) {
    Str body;
    Str title;
    ExtractYamlFrontMatter(markdown, &body, nullptr, &title);
    if (len(title) > 0) {
        TempStr res = str::DupTemp(title);
        str::Free(title);
        return res;
    }
    return {};
}

static cmark_parser* CreateMarkdownParser(Str data, int extraOpts = 0) {
    EnsureCmarkPluginsRegistered();
    cmark_parser* parser = cmark_parser_new(CMARK_OPT_DEFAULT | CMARK_OPT_FOOTNOTES | extraOpts);

    // no "autoheaderid": its slug rules differ from GitHub's, so the ids it
    // makes don't match the "#anchor" links such documents carry.
    // AddHeadingAnchors() emits them instead (#5883).
    // "highlight" is ==marked== (Obsidian), not a GFM extension.
    const char* exts[] = {"table", "strikethrough", "autolink", "tagfilter", "tasklist", "highlight"};
    for (const char* ext : exts) {
        cmark_syntax_extension* syntax = cmark_find_syntax_extension(ext);
        if (syntax) {
            cmark_parser_attach_syntax_extension(parser, syntax);
        }
    }

    cmark_parser_feed(parser, data.s, (size_t)len(data));
    return parser;
}

static const Str kSlugWhitespace = StrL(" \t\n\r");

// Share GitHub-style slugs between TOC links and heading anchors.
static Str MarkdownHeadingSlug(Str title) {
    str::Builder out;
    str::TrimAny(title, kSlugWhitespace.s);
    while (len(title) > 0 && str::ContainsChar(kSlugWhitespace, title.s[len(title) - 1])) {
        title.len--;
    }
    for (int i = 0; i < len(title); i++) {
        u8 c = (u8)title.s[i];
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
        if (c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.AppendChar((char)c);
        } else if (str::ContainsChar(kSlugWhitespace, (char)c)) {
            out.AppendChar('-');
        }
    }
    return out.TakeStr();
}

// cmark literals are length-prefixed and need not be NUL-terminated.
static Str CmarkLiteral(cmark_node* node) {
    cmark_chunk& chunk = node->as.literal;
    return chunk.data && chunk.len > 0 ? Str((char*)chunk.data, (int)chunk.len) : Str{};
}

static void AppendHeadingText(cmark_node* node, str::Builder* out) {
    cmark_node_type type = cmark_node_get_type(node);
    if (type == CMARK_NODE_TEXT || type == CMARK_NODE_CODE) {
        out->Append(CmarkLiteral(node));
        return;
    }
    for (cmark_node* child = cmark_node_first_child(node); child; child = cmark_node_next(child)) {
        AppendHeadingText(child, out);
    }
}

static Str ExtractHeadingTitle(cmark_node* heading) {
    str::Builder out;
    AppendHeadingText(heading, &out);
    return out.TakeStr();
}

template <typename F>
static void VisitMarkdownNodes(cmark_node* doc, cmark_node_type type, F visit) {
    cmark_iter* iter = cmark_iter_new(doc);
    cmark_event_type ev;
    while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
        cmark_node* node = cmark_iter_get_node(iter);
        if (ev == CMARK_EVENT_ENTER && cmark_node_get_type(node) == type) {
            visit(node);
        }
    }
    cmark_iter_free(iter);
}

static void ParseMarkdownHeadings(Str data, Vec<MarkdownHeadingItem>& headingsOut) {
    VecReset(headingsOut);
    if (len(data) == 0) {
        return;
    }

    Str body;
    ExtractYamlFrontMatter(data, &body, nullptr, nullptr);
    cmark_parser* parser = CreateMarkdownParser(body);
    cmark_node* doc = cmark_parser_finish(parser);
    cmark_parser_free(parser);
    if (!doc) {
        return;
    }

    VisitMarkdownNodes(doc, CMARK_NODE_HEADING, [&](cmark_node* node) {
        Str title = ExtractHeadingTitle(node);
        if (len(title) == 0) {
            return;
        }
        VecAppend(headingsOut, {title, MarkdownHeadingSlug(title), cmark_node_get_heading_level(node)});
    });
    cmark_node_free(doc);
}

// Extract <h1>..<h6> headings from HTML source, using each heading's id=""
// attribute (when present) as the in-page anchor. headingsOut items are heap-owned.
void ParseHtmlHeadingsData(Str data, Vec<MarkdownHeadingItem>& headingsOut) {
    VecReset(headingsOut);
    if (len(data) == 0) {
        return;
    }
    GumboHtmlParser parser(data);
    int headingLevel = 0;
    Str headingId;
    str::Builder text;
    HtmlToken* tok;
    while ((tok = parser.Next()) != nullptr) {
        if (tok->IsStartTag() && IsHeadingTag(tok->tag)) {
            headingLevel = (int)(tok->tag - Tag_H1) + 1;
            AttrInfo id = tok->GetAttrByName(StrL("id"));
            headingId = len(id.val) > 0 ? id.val : Str{};
            text.Reset();
            continue;
        }
        if (headingLevel == 0) {
            continue;
        }
        if (tok->IsText()) {
            text.Append(tok->s);
        } else if (tok->IsEndTag() && IsHeadingTag(tok->tag)) {
            // heap (not Temp) entity resolution: this runs on TOC worker threads
            // whose thread-local temp arena would leak on thread exit
            Str title = ResolveHtmlEntities(ToStr(text));
            str::TrimWSInPlace(title, str::TrimOpt::Both);
            if (len(title) > 0) {
                VecAppend(headingsOut, {title, str::Dup(headingId), headingLevel});
            } else {
                str::Free(title);
            }
            headingLevel = 0;
        }
    }
}

struct MdTocParseCtx {
    StrVec* files = nullptr;
    Vec<MarkdownFileToc>* tocs = nullptr;
    bool htmlMode = false;
    AtomicInt nextIdx;
};

static void MdTocParseWorker(MdTocParseCtx* ctx) {
    int n = len(*ctx->files);
    for (;;) {
        int i = AtomicIntInc(&ctx->nextIdx) - 1;
        if (i >= n) {
            break;
        }
        Str path = ctx->files->At(i);
        MarkdownFileToc* toc = &(*ctx->tocs)[i];
        toc->filePath = str::Dup(path);
        Str data = file::ReadFile(path);
        AutoFree dataOwner(data.s);
        if (ctx->htmlMode) {
            ParseHtmlHeadingsData(data, toc->headings);
        } else {
            ParseMarkdownHeadings(data, toc->headings);
        }
    }
}

// Parse headings from all files in parallel (up to CpuCoreCount() - 2 threads).
void ParseMarkdownTocsParallel(StrVec& files, bool htmlMode, Vec<MarkdownFileToc>& tocsOut) {
    int n = len(files);
    VecReset(tocsOut);
    if (n == 0) {
        return;
    }
    if (!VecResize(tocsOut, n)) {
        return;
    }

    EnsureCmarkPluginsRegistered();

    MdTocParseCtx ctx;
    ctx.files = &files;
    ctx.tocs = &tocsOut;
    ctx.htmlMode = htmlMode;
    AtomicIntSet(&ctx.nextIdx, 0);

    int numThreads = ClampI(CpuCoreCount() - 2, 1, n);

    Vec<ThreadHandle> threads;
    for (int t = 0; t < numThreads; t++) {
        auto fn = MkFunc0(MdTocParseWorker, &ctx);
        VecAppend(threads, StartThread(fn, StrL("MdTocParse")));
    }
    for (ThreadHandle& h : threads) {
        JoinThread(&h, -1);
    }
}

static const char* kMarkdownPageCssBody = R"CSS(
*, *::before, *::after { box-sizing: border-box; }
html { scroll-behavior: auto; }
body {
  font-family: var(--md-font, -apple-system, BlinkMacSystemFont, "Segoe UI", "Microsoft YaHei UI", "PingFang SC", Helvetica, Arial, sans-serif);
  font-size: var(--md-font-size, 16px);
  line-height: var(--md-line-height, 1.65);
  color: var(--fg);
  background: var(--bg);
  margin: 0;
  padding: 2rem clamp(1.25rem, 4vw, 3.5rem) 4rem;
  -webkit-font-smoothing: antialiased;
}
.md-article {
  max-width: var(--md-max-width, 840px);
  margin: 0 auto;
  word-wrap: break-word;
}
.md-article h1, .md-article h2, .md-article h3,
.md-article h4, .md-article h5, .md-article h6 {
  scroll-margin-top: 56px;
}

/* Independent Markdown Workspace Shell */
body.md-ws-enabled {
  padding: 0;
}
.md-ws-main {
  margin-left: var(--ws-sidebar-w, 280px);
  padding: 56px clamp(1.25rem, 4vw, 3.5rem) 4rem;
  min-height: 100vh;
  transition: margin-left .15s ease;
}
body.md-ws-enabled.ws-collapsed .md-ws-main {
  margin-left: 0;
}
#md-ws-topbar {
  position: fixed;
  top: 0;
  left: 0;
  right: 0;
  height: 40px;
  z-index: 900;
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 0 12px;
  background: var(--code-bg, var(--bg));
  border-bottom: 1px solid var(--border);
  font-size: 13px;
  color: var(--fg);
  user-select: none;
}
.ws-btn {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 4px;
  height: 26px;
  min-width: 26px;
  padding: 0 7px;
  border: 1px solid transparent;
  border-radius: 6px;
  background: transparent;
  color: var(--muted);
  cursor: pointer;
  font-size: 12px;
  line-height: 1;
  transition: background .12s, color .12s, border-color .12s;
}
.ws-btn:hover {
  background: var(--table-alt, rgba(127, 127, 127, 0.12));
  color: var(--fg);
  border-color: var(--border);
}
.ws-btn.active {
  color: var(--link);
  border-color: var(--link);
  background: rgba(9, 105, 218, 0.10);
}
.ws-btn:disabled {
  opacity: 0.38;
  cursor: default;
  pointer-events: none;
}
#md-ws-crumbs {
  flex: 1;
  min-width: 0;
  display: flex;
  align-items: center;
  gap: 2px;
  overflow-x: auto;
  white-space: nowrap;
  scrollbar-width: none;
}
#md-ws-crumbs::-webkit-scrollbar { display: none; }
.ws-crumb {
  border: none;
  background: transparent;
  color: var(--muted);
  font: inherit;
  font-size: 12.5px;
  padding: 3px 5px;
  border-radius: 5px;
  cursor: pointer;
  max-width: 220px;
  overflow: hidden;
  text-overflow: ellipsis;
  flex-shrink: 0;
}
.ws-crumb:hover {
  background: var(--table-alt, rgba(127, 127, 127, 0.12));
  color: var(--fg);
}
.ws-crumb-cur {
  color: var(--fg);
  font-weight: 600;
  cursor: default;
}
.ws-crumb-cur:hover {
  background: transparent;
}
.ws-crumb-sep {
  color: var(--muted);
  opacity: 0.55;
  font-size: 11px;
  flex-shrink: 0;
}
.ws-topbar-right {
  display: flex;
  align-items: center;
  gap: 6px;
  flex-shrink: 0;
}
#md-ws-stats {
  color: var(--muted);
  font-size: 12px;
  padding: 0 4px;
  white-space: nowrap;
}
.ws-select {
  height: 26px;
  padding: 0 6px;
  border: 1px solid var(--border);
  border-radius: 6px;
  background: var(--bg);
  color: var(--fg);
  font-size: 12px;
  cursor: pointer;
  outline: none;
}
.ws-select:focus {
  border-color: var(--link);
}
#md-ws-sidebar {
  position: fixed;
  top: 40px;
  left: 0;
  bottom: 0;
  width: var(--ws-sidebar-w, 280px);
  z-index: 850;
  display: flex;
  flex-direction: column;
  background: var(--code-bg, var(--bg));
  border-right: 1px solid var(--border);
  font-size: 13px;
  transition: transform .15s ease;
}
body.md-ws-enabled.ws-collapsed #md-ws-sidebar {
  transform: translateX(-100%);
  pointer-events: none;
}
.ws-pane {
  display: flex;
  flex-direction: column;
  min-height: 90px;
  overflow: hidden;
}
#md-ws-toc-pane {
  height: var(--ws-toc-h, 42%);
  flex-shrink: 0;
}
#md-ws-files-pane {
  flex: 1;
  min-height: 120px;
}
.ws-pane-hdr {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 6px;
  padding: 7px 10px 6px;
  border-bottom: 1px solid var(--border);
  font-size: 11.5px;
  font-weight: 600;
  color: var(--muted);
  letter-spacing: 0.02em;
  user-select: none;
  flex-shrink: 0;
}
.ws-pane-title {
  display: flex;
  align-items: center;
  gap: 6px;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}
.ws-badge {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  padding: 1px 5px;
  border-radius: 999px;
  font-size: 10.5px;
  font-weight: 600;
  background: var(--table-alt, rgba(127, 127, 127, 0.14));
  color: var(--muted);
}
.ws-pane-actions {
  display: flex;
  align-items: center;
  gap: 2px;
  flex-shrink: 0;
}
#md-ws-hsplit {
  height: 5px;
  cursor: row-resize;
  background: var(--border);
  opacity: 0.65;
  flex-shrink: 0;
  transition: opacity .12s, background .12s;
}
#md-ws-hsplit:hover, #md-ws-hsplit.dragging {
  opacity: 1;
  background: var(--link);
}
#md-ws-vsplit {
  position: absolute;
  top: 0;
  right: -3px;
  bottom: 0;
  width: 6px;
  cursor: col-resize;
  z-index: 10;
}
#md-ws-vsplit:hover, #md-ws-vsplit.dragging {
  background: var(--link);
  opacity: 0.45;
}
.ws-scroll {
  flex: 1;
  overflow-y: auto;
  overflow-x: hidden;
  padding: 6px;
}
.ws-toc-item {
  display: block;
  width: 100%;
  text-align: left;
  border: none;
  background: transparent;
  color: var(--muted);
  font: inherit;
  font-size: 12.5px;
  line-height: 1.45;
  padding: 4px 8px;
  border-radius: 5px;
  border-left: 2px solid transparent;
  cursor: pointer;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}
.ws-toc-item:hover {
  background: var(--table-alt, rgba(127, 127, 127, 0.12));
  color: var(--fg);
}
.ws-toc-item.active {
  color: var(--link);
  background: rgba(9, 105, 218, 0.10);
  border-left-color: var(--link);
  font-weight: 600;
}
.ws-dir-bar {
  padding: 6px 8px 4px;
  display: flex;
  flex-direction: column;
  gap: 5px;
  border-bottom: 1px solid var(--code-border, var(--border));
  flex-shrink: 0;
}
.ws-dir-status {
  color: var(--muted);
  overflow-wrap: anywhere;
  font-size: 11px;
}
.ws-dir-status:empty {
  display: none;
}
.ws-filter-row {
  display: flex;
  align-items: center;
  gap: 5px;
}
#md-ws-dirpath, #md-ws-filter {
  flex: 1;
  min-width: 0;
  height: 25px;
  padding: 0 8px;
  border: 1px solid var(--border);
  border-radius: 5px;
  background: var(--bg);
  color: var(--fg);
  font-size: 12px;
  outline: none;
}
#md-ws-dirpath:focus, #md-ws-filter:focus {
  border-color: var(--link);
}
.ws-file-row {
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 4px 6px;
  border-radius: 5px;
  cursor: pointer;
  color: var(--fg);
  font-size: 12.5px;
  line-height: 1.35;
}
.ws-file-row:hover {
  background: var(--table-alt, rgba(127, 127, 127, 0.12));
}
.ws-file-row.current {
  background: rgba(9, 105, 218, 0.11);
  color: var(--link);
  font-weight: 600;
}
.ws-file-icon {
  flex-shrink: 0;
  width: 24px;
  text-align: center;
  font-size: 10px;
  font-weight: 700;
  padding: 1px 2px;
  border-radius: 4px;
  background: var(--table-alt, rgba(127, 127, 127, 0.14));
  color: var(--muted);
  letter-spacing: 0.02em;
}
.ws-file-row.is-dir .ws-file-icon {
  background: transparent;
  font-size: 13px;
}
.ws-file-row.is-md .ws-file-icon {
  background: rgba(9, 105, 218, 0.14);
  color: var(--link);
}
.ws-file-name {
  flex: 1;
  min-width: 0;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}
.ws-file-openwin {
  opacity: 0;
  border: none;
  background: transparent;
  color: var(--muted);
  font-size: 12px;
  padding: 1px 4px;
  border-radius: 4px;
  cursor: pointer;
  flex-shrink: 0;
}
.ws-file-row:hover .ws-file-openwin {
  opacity: 0.85;
}
.ws-file-openwin:hover {
  opacity: 1 !important;
  background: var(--border);
  color: var(--fg);
}
.ws-empty {
  padding: 14px 10px;
  text-align: center;
  color: var(--muted);
  font-size: 12px;
}
@media (max-width: 860px) {
  .md-ws-main {
    margin-left: 0;
    padding: 52px 1rem 3rem;
  }
  #md-ws-sidebar {
    box-shadow: 4px 0 20px rgba(0, 0, 0, 0.22);
  }
  #md-ws-stats {
    display: none;
  }
}
@media print {
  #md-ws-topbar, #md-ws-sidebar {
    display: none !important;
  }
  .md-ws-main {
    margin-left: 0 !important;
    padding: 0 !important;
  }
}
.md-article > *:first-child { margin-top: 0 !important; }
a { color: var(--link); text-decoration: none; }
a:hover { text-decoration: underline; }
mark { background: var(--mark); color: var(--mark-fg); padding: 0 .18em; border-radius: .2em; }
h1,h2,h3,h4,h5,h6 {
  margin-top: 1.6em;
  margin-bottom: .7em;
  font-weight: 650;
  line-height: 1.28;
  letter-spacing: -0.01em;
}
h1 { font-size: 2em; border-bottom: 1px solid var(--border); padding-bottom: .32em; }
h2 { font-size: 1.5em; border-bottom: 1px solid var(--border); padding-bottom: .28em; }
h3 { font-size: 1.25em; }
h4 { font-size: 1.05em; }
h5, h6 { font-size: .95em; color: var(--muted); }
p, ul, ol, blockquote, table, pre, details { margin-top: 0; margin-bottom: 1.05em; }
ul, ol { padding-left: 1.8em; }
li + li { margin-top: .25em; }
input[type="checkbox"] { margin: 0 .4em .15em -1.3em; vertical-align: middle; accent-color: var(--link); }
hr { height: 2px; border: 0; background: var(--border); margin: 1.8em 0; }
code, pre {
  font-family: "Cascadia Code", "JetBrains Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 86%;
}
pre {
  background: var(--code-bg);
  border: 1px solid var(--code-border);
  padding: 14px 16px;
  overflow: auto;
  border-radius: 8px;
  line-height: 1.5;
}
code {
  background: var(--code-bg);
  padding: .18em .4em;
  border-radius: 5px;
}
pre code { background: transparent; padding: 0; border-radius: 0; font-size: inherit; }
pre.mermaid {
  background: transparent;
  border: none;
  text-align: center;
  overflow: visible;
  padding: 8px 0;
  --pele-bg: transparent; --pele-fg: var(--fg); --pele-muted: var(--muted); --pele-line: var(--fg);
  --pele-surface: var(--code-bg); --pele-surface-alt: var(--border); --pele-border: var(--border);
  --pele-accent: var(--link);
}
pre.mermaid svg { max-width: 100%; height: auto; cursor: zoom-in; }
pre[data-lang]::before {
  content: attr(data-lang);
  display: block;
  margin-bottom: 8px;
  font-size: 11px;
  font-weight: 600;
  letter-spacing: .04em;
  text-transform: uppercase;
  color: var(--muted);
  font-family: var(--md-font, -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif);
}
.code-block { position: relative; margin-bottom: 1.05em; }
.code-block pre { margin-bottom: 0; }
.code-copy {
  position: absolute;
  top: 8px;
  right: 8px;
  padding: 5px 6px;
  line-height: 0;
  color: var(--muted);
  background: var(--bg);
  border: 1px solid var(--border);
  border-radius: 6px;
  cursor: pointer;
  opacity: 0;
  transition: opacity .15s ease;
}
.code-block:hover .code-copy, .code-copy:focus-visible { opacity: 1; }
.code-copy:hover { color: var(--fg); border-color: var(--link); }
blockquote {
  margin: 0 0 1.05em;
  padding: .2em 1em;
  color: var(--muted);
  border-left: .25em solid var(--border);
}
blockquote > :last-child { margin-bottom: 0; }
table { border-collapse: collapse; width: max-content; max-width: 100%; display: block; overflow-x: auto; }
table th, table td { border: 1px solid var(--border); padding: 7px 13px; }
table th { background: var(--code-bg); font-weight: 600; }
table tr:nth-child(2n) td { background: var(--table-alt); }
img { max-width: 100%; height: auto; border-radius: 6px; cursor: zoom-in; }
.md-frontmatter {
  background: var(--code-bg);
  border: 1px solid var(--border);
  border-radius: 8px;
  padding: 8px 14px;
  margin-bottom: 1.5em;
  font-size: 0.9em;
}
.md-frontmatter summary {
  cursor: pointer;
  font-weight: 600;
  color: var(--muted);
  user-select: none;
}
.md-fm-table { display: table; width: 100%; margin: 8px 0 2px; border-collapse: collapse; }
.md-fm-table th, .md-fm-table td { border: 0; border-top: 1px solid var(--border); padding: 5px 8px; text-align: left; background: transparent !important; }
.md-fm-table th { width: 130px; color: var(--muted); font-weight: 600; vertical-align: top; }
.md-callout {
  border-left: 4px solid var(--callout-color, var(--link));
  background: var(--callout-bg, var(--code-bg));
  border-radius: 0 8px 8px 0;
  padding: 10px 14px;
  margin: 0 0 1.05em;
}
.md-callout-title {
  display: flex;
  align-items: center;
  gap: 7px;
  font-weight: 650;
  color: var(--callout-color, var(--link));
  margin-bottom: 6px;
}
.md-callout-body > :last-child { margin-bottom: 0; }
.md-callout-note, .md-callout-info { --callout-color: #2f81f7; --callout-bg: rgba(47,129,247,.08); }
.md-callout-tip, .md-callout-success { --callout-color: #2da44e; --callout-bg: rgba(45,164,78,.08); }
.md-callout-important { --callout-color: #8250df; --callout-bg: rgba(130,80,223,.08); }
.md-callout-warning { --callout-color: #d29922; --callout-bg: rgba(210,153,34,.10); }
.md-callout-caution, .md-callout-danger { --callout-color: #cf222e; --callout-bg: rgba(207,34,46,.08); }
.md-callout-example { --callout-color: #7c3aed; --callout-bg: rgba(124,58,237,.08); }
.md-callout-quote { --callout-color: var(--muted); --callout-bg: var(--code-bg); }
.md-math-block { overflow-x: auto; overflow-y: hidden; padding: 6px 0; text-align: center; margin: .8em 0; }
.footnotes { margin-top: 2.2em; padding-top: 1em; border-top: 1px solid var(--border); font-size: .9em; color: var(--muted); }
.md-lightbox {
  position: fixed; inset: 0; z-index: 9999;
  background: rgba(0, 0, 0, .82);
  display: flex; align-items: center; justify-content: center;
  padding: 24px; cursor: zoom-out;
}
.md-lightbox img, .md-lightbox svg {
  max-width: 94vw; max-height: 92vh;
  background: var(--bg); border-radius: 6px;
  box-shadow: 0 12px 48px rgba(0,0,0,.45);
}
.hljs-comment, .hljs-quote { color: var(--syntax-comment); font-style: italic; }
.hljs-keyword, .hljs-selector-tag, .hljs-subst, .hljs-deletion { color: var(--syntax-keyword); }
.hljs-string, .hljs-doctag, .hljs-regexp { color: var(--syntax-string); }
.hljs-number, .hljs-literal, .hljs-variable, .hljs-template-variable, .hljs-attr, .hljs-attribute { color: var(--syntax-constant); }
.hljs-title, .hljs-section, .hljs-title\.function_ { color: var(--syntax-function); }
.hljs-type, .hljs-built_in, .hljs-class .hljs-title { color: var(--syntax-type); }
.hljs-symbol, .hljs-bullet, .hljs-link, .hljs-meta { color: var(--syntax-variable); }
.hljs-addition, .hljs-tag, .hljs-name { color: var(--syntax-tag); }
.hljs-strong { font-weight: bold; }
.hljs-emphasis { font-style: italic; }
)CSS";

struct CodeBlockCounts {
    int mermaid = 0;
    // fences that name a language other than mermaid: highlighted
    int withLang = 0;
    // fences without a language
    int plain = 0;
    int math = 0;
};

struct ProtectedMath {
    Str text;
    bool display = false;
};

static void FreeProtectedMath(Vec<ProtectedMath>& items) {
    for (ProtectedMath& m : items) {
        str::Free(m.text);
    }
    VecReset(items);
}

static bool IsInlineMathDelimiter(Str s, int idx) {
    if (idx < 0 || idx >= len(s) || s.s[idx] != '$') {
        return false;
    }
    if (idx > 0 && s.s[idx - 1] == '\\') {
        return false;
    }
    if (idx + 1 < len(s) && s.s[idx + 1] == '$') {
        return false;
    }
    return true;
}

// Protect $$...$$ and $...$ outside fenced code blocks and inline code spans
// so cmark-gfm does not turn LaTeX underscores or asterisks into <em>.
static void ProtectMathRegions(Str md, str::Builder& out, Vec<ProtectedMath>& mathOut) {
    int n = len(md);
    int i = 0;
    bool atLineStart = true;
    char fenceChar = 0;
    int fenceLen = 0;

    while (i < n) {
        if (atLineStart) {
            int j = i;
            int spaces = 0;
            while (j < n && md.s[j] == ' ' && spaces < 3) {
                j++;
                spaces++;
            }
            char fc = (j < n) ? md.s[j] : 0;
            if (fc == '`' || fc == '~') {
                int k = j;
                while (k < n && md.s[k] == fc) {
                    k++;
                }
                int count = k - j;
                if (fenceChar == 0 && count >= 3) {
                    // For backtick fences, CommonMark forbids backticks in info string.
                    bool validFence = true;
                    if (fc == '`') {
                        for (int m = k; m < n && md.s[m] != '\n' && md.s[m] != '\r'; m++) {
                            if (md.s[m] == '`') {
                                validFence = false;
                                break;
                            }
                        }
                    }
                    if (validFence) {
                        fenceChar = fc;
                        fenceLen = count;
                    }
                } else if (fenceChar == fc && count >= fenceLen) {
                    bool onlyWs = true;
                    for (int m = k; m < n && md.s[m] != '\n' && md.s[m] != '\r'; m++) {
                        if (md.s[m] != ' ' && md.s[m] != '\t') {
                            onlyWs = false;
                            break;
                        }
                    }
                    if (onlyWs) {
                        fenceChar = 0;
                        fenceLen = 0;
                    }
                }
            }
            if (fenceChar != 0) {
                while (i < n) {
                    char c = md.s[i++];
                    out.AppendChar(c);
                    if (c == '\n') {
                        break;
                    }
                }
                atLineStart = true;
                continue;
            }
        }

        char c = md.s[i];
        if (c == '\n') {
            out.AppendChar(c);
            i++;
            atLineStart = true;
            continue;
        }
        atLineStart = false;

        // Skip inline code spans (`...`, ``...``)
        if (c == '`' && (i == 0 || md.s[i - 1] != '\\')) {
            int ticks = 0;
            while (i + ticks < n && md.s[i + ticks] == '`') {
                ticks++;
            }
            int end = i + ticks;
            bool foundClose = false;
            while (end < n) {
                if (md.s[end] == '`') {
                    int cTicks = 0;
                    while (end + cTicks < n && md.s[end + cTicks] == '`') {
                        cTicks++;
                    }
                    if (cTicks == ticks) {
                        end += cTicks;
                        foundClose = true;
                        break;
                    }
                    end += cTicks;
                } else {
                    end++;
                }
            }
            if (foundClose) {
                out.Append(Str(md.s + i, end - i));
                i = end;
            } else {
                out.Append(Str(md.s + i, ticks));
                i += ticks;
            }
            continue;
        }

        // Display math: $$...$$
        if (c == '$' && i + 1 < n && md.s[i + 1] == '$' && (i == 0 || md.s[i - 1] != '\\')) {
            int j = i + 2;
            int close = -1;
            while (j + 1 < n) {
                if (md.s[j] == '$' && md.s[j + 1] == '$' && md.s[j - 1] != '\\') {
                    close = j;
                    break;
                }
                j++;
            }
            if (close > i + 2) {
                int idx = len(mathOut);
                VecAppend(mathOut, ProtectedMath{str::Dup(Str(md.s + i + 2, close - (i + 2))), true});
                out.Append(fmt("\n\n@@SM_MATH_D_%d@@\n\n", idx));
                i = close + 2;
                continue;
            }
        }

        // Inline math: $...$ (single line, Pandoc/Obsidian-style boundary guards)
        if (IsInlineMathDelimiter(md, i) && i + 1 < n && md.s[i + 1] != ' ' && md.s[i + 1] != '\t' &&
            md.s[i + 1] != '\n' && md.s[i + 1] != '\r') {
            int j = i + 1;
            int close = -1;
            while (j < n && md.s[j] != '\n' && md.s[j] != '\r') {
                if (md.s[j] == '$' && md.s[j - 1] != '\\') {
                    if (j + 1 < n && md.s[j + 1] == '$') {
                        j += 2;
                        continue;
                    }
                    if (md.s[j - 1] != ' ' && md.s[j - 1] != '\t' &&
                        !(j + 1 < n && md.s[j + 1] >= '0' && md.s[j + 1] <= '9')) {
                        close = j;
                        break;
                    }
                }
                j++;
            }
            if (close > i + 1) {
                int idx = len(mathOut);
                VecAppend(mathOut, ProtectedMath{str::Dup(Str(md.s + i + 1, close - (i + 1))), false});
                out.Append(fmt("@@SM_MATH_I_%d@@", idx));
                i = close + 1;
                continue;
            }
        }

        out.AppendChar(c);
        i++;
    }
}

static void RestoreMathTokens(Str html, const Vec<ProtectedMath>& mathTokens, str::Builder& out, int* mathCountOut) {
    *mathCountOut = 0;
    if (len(mathTokens) == 0) {
        out.Append(html);
        return;
    }
    const Str kDispP = StrL("<p>@@SM_MATH_D_");
    const Str kDisp = StrL("@@SM_MATH_D_");
    const Str kInl = StrL("@@SM_MATH_I_");
    int i = 0;
    int n = len(html);
    while (i < n) {
        if (html.s[i] == '<' && i + len(kDispP) < n && str::StartsWith(Str(html.s + i, n - i), kDispP)) {
            int p = i + len(kDispP);
            int idx = 0;
            int dStart = p;
            while (p < n && html.s[p] >= '0' && html.s[p] <= '9') {
                idx = idx * 10 + (html.s[p] - '0');
                p++;
            }
            if (p > dStart && str::StartsWith(Str(html.s + p, n - p), StrL("@@</p>")) && idx >= 0 &&
                idx < len(mathTokens)) {
                out.Append(StrL("<div class=\"md-math-block\">$$"));
                AppendHtmlEscaped(out, mathTokens[idx].text);
                out.Append(StrL("$$</div>"));
                (*mathCountOut)++;
                i = p + 6;
                continue;
            }
        }
        if (html.s[i] == '@' && i + len(kDisp) < n &&
            (str::StartsWith(Str(html.s + i, n - i), kDisp) || str::StartsWith(Str(html.s + i, n - i), kInl))) {
            bool disp = str::StartsWith(Str(html.s + i, n - i), kDisp);
            int p = i + len(kDisp);
            int idx = 0;
            int dStart = p;
            while (p < n && html.s[p] >= '0' && html.s[p] <= '9') {
                idx = idx * 10 + (html.s[p] - '0');
                p++;
            }
            if (p > dStart && p + 1 < n && html.s[p] == '@' && html.s[p + 1] == '@' && idx >= 0 &&
                idx < len(mathTokens)) {
                out.Append(disp ? StrL("<div class=\"md-math-block\">$$") : StrL("<span class=\"md-math-inline\">$"));
                AppendHtmlEscaped(out, mathTokens[idx].text);
                out.Append(disp ? StrL("$$</div>") : StrL("$</span>"));
                (*mathCountOut)++;
                i = p + 2;
                continue;
            }
        }
        out.AppendChar(html.s[i++]);
    }
}

static bool LookupCalloutType(Str tag, Str* kindOut, Str* titleOut, const char** iconSvgOut) {
    struct CalloutDef {
        const char* tag;
        const char* kind;
        const char* title;
        const char* svg;
    };
    static const char* kIconInfo =
        "<svg width=\"16\" height=\"16\" viewBox=\"0 0 16 16\" fill=\"currentColor\"><path d=\"M0 8a8 8 0 1 1 16 0A8 8 0 0 1 0 8Zm8-6.5a6.5 6.5 0 1 0 0 13 6.5 6.5 0 0 0 0-13ZM6.5 7.75A.75.75 0 0 1 7.25 7h1a.75.75 0 0 1 .75.75v2.75h.25a.75.75 0 0 1 0 1.5h-2a.75.75 0 0 1 0-1.5h.25v-2h-.25a.75.75 0 0 1-.75-.75ZM8 6a1 1 0 1 1 0-2 1 1 0 0 1 0 2Z\"/></svg>";
    static const char* kIconTip =
        "<svg width=\"16\" height=\"16\" viewBox=\"0 0 16 16\" fill=\"currentColor\"><path d=\"M8 1.5c-2.363 0-4 1.69-4 3.75 0 .984.424 1.625.984 2.304l.214.253c.223.264.47.556.673.848.284.411.537.896.621 1.49a.75.75 0 0 1-1.484.211c-.04-.282-.163-.547-.37-.847a8.456 8.456 0 0 0-.542-.68c-.084-.1-.173-.205-.268-.32C3.201 7.75 2.5 6.766 2.5 5.25 2.5 2.31 4.863 0 8 0s5.5 2.31 5.5 5.25c0 1.516-.701 2.5-1.328 3.259-.095.115-.184.22-.268.319-.207.245-.383.453-.541.681-.208.3-.33.565-.37.847a.751.751 0 0 1-1.485-.212c.084-.593.337-1.078.621-1.489.203-.292.45-.584.673-.848.075-.088.147-.173.213-.253.561-.679.985-1.32.985-2.304 0-2.06-1.637-3.75-4-3.75ZM5.75 12h4.5a.75.75 0 0 1 0 1.5h-4.5a.75.75 0 0 1 0-1.5ZM6 15.25a.75.75 0 0 1 .75-.75h2.5a.75.75 0 0 1 0 1.5h-2.5a.75.75 0 0 1-.75-.75Z\"/></svg>";
    static const char* kIconWarn =
        "<svg width=\"16\" height=\"16\" viewBox=\"0 0 16 16\" fill=\"currentColor\"><path d=\"M6.457 1.047c.659-1.234 2.427-1.234 3.086 0l6.082 11.378A1.75 1.75 0 0 1 14.082 15H1.918a1.75 1.75 0 0 1-1.543-2.575Zm1.763.707a.25.25 0 0 0-.44 0L1.698 13.132a.25.25 0 0 0 .22.368h12.164a.25.25 0 0 0 .22-.368Zm.53 3.996v2.5a.75.75 0 0 1-1.5 0v-2.5a.75.75 0 0 1 1.5 0ZM9 11a1 1 0 1 1-2 0 1 1 0 0 1 2 0Z\"/></svg>";
    static const char* kIconDanger =
        "<svg width=\"16\" height=\"16\" viewBox=\"0 0 16 16\" fill=\"currentColor\"><path d=\"M4.47.22A.749.749 0 0 1 5 0h6c.199 0 .389.079.53.22l4.25 4.25c.141.14.22.331.22.53v6a.749.749 0 0 1-.22.53l-4.25 4.25A.749.749 0 0 1 11 16H5a.749.749 0 0 1-.53-.22L.22 11.53A.749.749 0 0 1 0 11V5c0-.199.079-.389.22-.53Zm.84 1.28L1.5 5.31v5.38l3.81 3.81h5.38l3.81-3.81V5.31L10.69 1.5ZM8 4a.75.75 0 0 1 .75.75v3.5a.75.75 0 0 1-1.5 0v-3.5A.75.75 0 0 1 8 4Zm0 8a1 1 0 1 1 0-2 1 1 0 0 1 0 2Z\"/></svg>";
    static const CalloutDef defs[] = {
        {"NOTE", "note", "Note", kIconInfo},
        {"INFO", "info", "Info", kIconInfo},
        {"TIP", "tip", "Tip", kIconTip},
        {"SUCCESS", "success", "Success", kIconTip},
        {"IMPORTANT", "important", "Important", kIconInfo},
        {"WARNING", "warning", "Warning", kIconWarn},
        {"CAUTION", "caution", "Caution", kIconDanger},
        {"DANGER", "danger", "Danger", kIconDanger},
        {"EXAMPLE", "example", "Example", kIconTip},
        {"QUOTE", "quote", "Quote", kIconInfo},
    };
    for (const auto& d : defs) {
        if (str::EqI(tag, Str(d.tag))) {
            *kindOut = Str(d.kind);
            *titleOut = Str(d.title);
            *iconSvgOut = d.svg;
            return true;
        }
    }
    return false;
}

// Rewrite GitHub Alerts / Obsidian Callouts:
//   <blockquote>\n<p>[!NOTE]...</blockquote> -> <div class="md-callout ...">
static void TransformCallouts(Str html, str::Builder& out) {
    const Str kOpen = StrL("<blockquote>");
    const Str kClose = StrL("</blockquote>");
    Str rest = html;
    while (rest) {
        Str before, after;
        if (!str::Cut(rest, kOpen, &before, &after)) {
            out.Append(rest);
            break;
        }
        out.Append(before);

        // Find matching closing </blockquote> accounting for nested blockquotes
        int depth = 1;
        int pos = 0;
        int innerEnd = -1;
        while (pos < len(after)) {
            if (after.s[pos] == '<') {
                Str tail(after.s + pos, len(after) - pos);
                if (str::StartsWith(tail, kOpen)) {
                    depth++;
                    pos += len(kOpen);
                    continue;
                }
                if (str::StartsWith(tail, kClose)) {
                    depth--;
                    if (depth == 0) {
                        innerEnd = pos;
                        break;
                    }
                    pos += len(kClose);
                    continue;
                }
            }
            pos++;
        }
        if (innerEnd < 0) {
            out.Append(kOpen);
            rest = after;
            continue;
        }

        Str inner(after.s, innerEnd);
        Str nextRest(after.s + innerEnd + len(kClose), len(after) - innerEnd - len(kClose));
        Str trimmed = inner;
        str::TrimWsBoth(trimmed);
        if (!str::StartsWith(trimmed, StrL("<p>[!"))) {
            out.Append(kOpen);
            TransformCallouts(inner, out);
            out.Append(kClose);
            rest = nextRest;
            continue;
        }
        Str afterTagStart(trimmed.s + 5, len(trimmed) - 5);
        Str tagName, afterBracket;
        if (!str::CutChar(afterTagStart, ']', &tagName, &afterBracket)) {
            out.Append(kOpen);
            out.Append(inner);
            out.Append(kClose);
            rest = nextRest;
            continue;
        }
        Str kind, defTitle;
        const char* iconSvg = nullptr;
        if (!LookupCalloutType(tagName, &kind, &defTitle, &iconSvg)) {
            out.Append(kOpen);
            out.Append(inner);
            out.Append(kClose);
            rest = nextRest;
            continue;
        }

        // Check optional custom title on same line or <br /> before rest of paragraph
        Str title = defTitle;
        Str body = afterBracket;
        bool openParagraph = true;
        if (str::StartsWith(body, StrL("<br />\n")) || str::StartsWith(body, StrL("<br/>\n"))) {
            int skip = body.s[3] == ' ' ? 7 : 6;
            body = Str(body.s + skip, len(body) - skip);
        } else if (str::StartsWith(body, StrL("\n"))) {
            body = Str(body.s + 1, len(body) - 1);
        } else if (str::StartsWith(body, StrL("</p>"))) {
            body = Str(body.s + 4, len(body) - 4);
            openParagraph = false;
        } else if (str::StartsWith(body, StrL(" "))) {
            // Inline custom title up to <br or </p> or \n
            Str lineRest = body;
            Str beforeSub;
            int cut = len(lineRest);
            if (str::Cut(lineRest, StrL("<br"), &beforeSub, nullptr)) cut = std::min(cut, len(beforeSub));
            if (str::Cut(lineRest, StrL("</p>"), &beforeSub, nullptr)) cut = std::min(cut, len(beforeSub));
            if (str::CutChar(lineRest, '\n', &beforeSub, nullptr)) cut = std::min(cut, len(beforeSub));
            Str customTitle(lineRest.s, cut);
            str::TrimWsBoth(customTitle);
            if (len(customTitle) > 0) {
                title = customTitle;
            }
            body = Str(lineRest.s + cut, len(lineRest) - cut);
            if (str::StartsWith(body, StrL("<br />\n"))) {
                body = Str(body.s + 7, len(body) - 7);
            } else if (str::StartsWith(body, StrL("<br/>\n"))) {
                body = Str(body.s + 6, len(body) - 6);
            } else if (str::StartsWith(body, StrL("</p>"))) {
                body = Str(body.s + 4, len(body) - 4);
                openParagraph = false;
            } else if (str::StartsWith(body, StrL("\n"))) {
                body = Str(body.s + 1, len(body) - 1);
            }
        }

        out.Append(fmt("<div class=\"md-callout md-callout-%s\"><div class=\"md-callout-title\">", kind));
        out.Append(Str(iconSvg));
        out.Append(StrL("<span>"));
        out.Append(title);
        out.Append(StrL("</span></div><div class=\"md-callout-body\">"));
        if (openParagraph) {
            out.Append(StrL("<p>"));
        }
        TransformCallouts(body, out);
        out.Append(StrL("</div></div>"));
        rest = nextRest;
    }
}

// cmark emits <pre><code class="language-mermaid">…</code></pre> for ```mermaid
// fences. Pele mounts <pre class="mermaid">. Other languages get
// <pre data-lang="python">, which the page shows as a label.
static CodeBlockCounts RewriteCodeBlocks(str::Builder& out, Str body) {
    CodeBlockCounts counts;
    for (Str rest = body; rest;) {
        Str after;
        if (!str::Cut(rest, StrL("<pre><code>"), nullptr, &after)) {
            break;
        }
        counts.plain++;
        rest = after;
    }

    const Str kOpen = StrL("<pre><code class=\"language-");
    const Str kCloseCodePre = StrL("</code></pre>");
    constexpr int kMaxFenceAttrLen = 64;

    Str rest = body;
    while (rest) {
        Str before, afterOpen;
        bool found = str::Cut(rest, kOpen, &before, &afterOpen);
        out.Append(before);
        if (!found) {
            break;
        }
        Str fromOpen(afterOpen.s - len(kOpen), len(afterOpen) + len(kOpen));
        Str attrs, content;
        if (!str::CutChar(afterOpen, '>', &attrs, &content) || len(attrs) > kMaxFenceAttrLen) {
            out.Append(kOpen);
            rest = afterOpen;
            continue;
        }

        int langLen = 0;
        while (langLen < len(attrs) && attrs.s[langLen] != '"' && attrs.s[langLen] != ' ') {
            langLen++;
        }
        Str lang(attrs.s, langLen);
        if (!str::EqI(lang, StrL("mermaid"))) {
            // cmark has already HTML-escaped the language name
            out.Append(StrL("<pre data-lang=\""));
            out.Append(lang);
            out.Append(StrL("\"><code class=\"language-"));
            out.Append(Str(attrs.s, len(attrs) + 1));
            counts.withLang++;
            rest = content;
            continue;
        }

        Str block;
        if (!str::Cut(content, kCloseCodePre, &block, &rest)) {
            out.Append(fromOpen);
            break;
        }
        // cmark has already HTML-escaped the diagram text.
        out.Append(StrL("<pre class=\"mermaid\">"));
        out.Append(block);
        out.Append(StrL("</pre>"));
        counts.mermaid++;
    }
    return counts;
}

// pele.min.js (Pele 1.13.0, a Mermaid renderer) lives in IDR_EMBEDDED_PAK and
// mermaid-run.js is kMermaidRunJs, both served from the markdown virtual host
// (GetDataForUrl). Not inline, so kMarkdownCsp can allow just these two scripts.
// Must match kMdVirtualHost in MarkdownModel.cpp.
static const char kMermaidBootstrap[] = R"HTML(
<script src="https://sumatrapdf.markdown/pele.min.js"></script>
<script src="https://sumatrapdf.markdown/mermaid-run.js"></script>
)HTML";

static const char kMermaidRunJs[] = R"JS(
(function () {
  if (typeof pele === "undefined" || !pele.mount) return;
  document.querySelectorAll("pre.mermaid").forEach(function (el) {
    pele.mount(el, el.textContent);
  });
})();
)JS";

// Raw HTML in markdown is rendered (#6380), so the page must not run the
// document's script (e.g. <img onerror=...>): only our embedded reader scripts.
static const char kMarkdownCsp[] =
    "<meta http-equiv=\"Content-Security-Policy\" content=\""
    "default-src 'self' data:; connect-src 'self'; img-src * data:; media-src * data:; font-src 'self' data:; "
    "style-src 'self' 'unsafe-inline'; "
    "script-src https://sumatrapdf.markdown/pele.min.js https://sumatrapdf.markdown/mermaid-run.js "
    "https://sumatrapdf.markdown/_md_assets/highlight.min.js "
    "https://sumatrapdf.markdown/_md_assets/katex.min.js "
    "https://sumatrapdf.markdown/_md_assets/katex-auto-render.min.js "
    "https://sumatrapdf.markdown/md-reader.js; "
    "object-src 'none'; frame-src 'none'; base-uri 'none'; form-action 'none'\">";

Str MermaidRunJs() {
    return Str(kMermaidRunJs, (int)(sizeof(kMermaidRunJs) - 1));
}

static const char kKatexCssTag[] =
    "<link rel=\"stylesheet\" href=\"https://sumatrapdf.markdown/_md_assets/katex.min.css\">\n";
static const char kKatexScripts[] =
    "<script src=\"https://sumatrapdf.markdown/_md_assets/katex.min.js\"></script>\n"
    "<script src=\"https://sumatrapdf.markdown/_md_assets/katex-auto-render.min.js\"></script>\n";
static const char kCodeHighlightScript[] =
    "<script src=\"https://sumatrapdf.markdown/_md_assets/highlight.min.js\"></script>\n";
static const char kMdReaderScript[] = "<script src=\"https://sumatrapdf.markdown/md-reader.js\"></script>\n";

static const char kMdReaderJs[] = R"JS(
(function () {
  var svg = '<svg width="15" height="15" viewBox="0 0 16 16" fill="currentColor" aria-hidden="true"><path d="';
  var copyIcon = svg + 'M0 6.75C0 5.78.78 5 1.75 5h1.5a.75.75 0 0 1 0 1.5h-1.5a.25.25 0 0 0-.25.25v7.5c0 .14.11.25.25.25h7.5a.25.25 0 0 0 .25-.25v-1.5a.75.75 0 0 1 1.5 0v1.5A1.75 1.75 0 0 1 9.25 16h-7.5A1.75 1.75 0 0 1 0 14.25Zm5-5C5 .78 5.78 0 6.75 0h7.5C15.22 0 16 .78 16 1.75v7.5A1.75 1.75 0 0 1 14.25 11h-7.5A1.75 1.75 0 0 1 5 9.25Zm1.75-.25a.25.25 0 0 0-.25.25v7.5c0 .14.11.25.25.25h7.5a.25.25 0 0 0 .25-.25v-7.5a.25.25 0 0 0-.25-.25Z"/></svg>';
  var doneIcon = svg + 'M13.78 4.22a.75.75 0 0 1 0 1.06l-7.25 7.25a.75.75 0 0 1-1.06 0L2.22 9.28a.75.75 0 0 1 1.06-1.06L6 10.94l6.72-6.72a.75.75 0 0 1 1.06 0Z"/></svg>';

  document.querySelectorAll("pre > code").forEach(function (code) {
    var pre = code.parentElement;
    if (pre.classList.contains("mermaid")) { return; }
    if (window.hljs && typeof window.hljs.highlightElement === "function") {
      try { window.hljs.highlightElement(code); } catch (e) {}
    }
    var box = document.createElement("div");
    box.className = "code-block";
    pre.parentNode.insertBefore(box, pre);
    box.appendChild(pre);
    var btn = document.createElement("button");
    btn.type = "button";
    btn.className = "code-copy";
    btn.title = "Copy code";
    btn.innerHTML = copyIcon;
    btn.addEventListener("click", function () {
      if (!navigator.clipboard) { return; }
      navigator.clipboard.writeText(code.textContent).then(function () {
        btn.innerHTML = doneIcon;
        setTimeout(function () { btn.innerHTML = copyIcon; }, 1500);
      }).catch(function () {});
    });
    box.appendChild(btn);
  });

  if (typeof renderMathInElement === "function") {
    try {
      renderMathInElement(document.body, {
        delimiters: [
          { left: "$$", right: "$$", display: true },
          { left: "$", right: "$", display: false }
        ],
        throwOnError: false,
        strict: false
      });
    } catch (e) {}
  }

  // Image / diagram click-to-zoom lightbox
  var lb = null;
  function closeLightbox() {
    if (lb) { lb.remove(); lb = null; }
  }
  document.addEventListener("keydown", function (e) {
    if (e.key === "Escape" && lb) { closeLightbox(); }
  });
  document.addEventListener("click", function (e) {
    var img = e.target.closest(".md-article img");
    var mSvg = !img ? e.target.closest("pre.mermaid svg") : null;
    if (!img && !mSvg) { return; }
    e.preventDefault();
    closeLightbox();
    lb = document.createElement("div");
    lb.className = "md-lightbox";
    if (img) {
      var copy = document.createElement("img");
      copy.src = img.currentSrc || img.src;
      copy.alt = img.alt || "";
      lb.appendChild(copy);
    } else {
      lb.appendChild(mSvg.cloneNode(true));
    }
    lb.addEventListener("click", closeLightbox);
    document.body.appendChild(lb);
  });

  // Compute word count + reading progress + ScrollSpy heading index
  var article = document.querySelector(".md-article") || document.body;
  var txt = article.innerText || "";
  var cjk = (txt.match(/[\u3400-\u9fff\uf900-\ufaff]/g) || []).length;
  var latin = (txt.replace(/[\u3400-\u9fff\uf900-\ufaff]/g, " ").match(/[A-Za-z0-9_]+/g) || []).length;
  var words = cjk + latin;
  var readMin = words > 0 ? Math.max(1, Math.round(words / 220)) : 0;

  var headings = Array.prototype.slice.call(document.querySelectorAll(".md-article h1, .md-article h2, .md-article h3, .md-article h4, .md-article h5, .md-article h6"));
  var lastPct = -1;
  var lastHeading = -1;
  var timer = null;
  var tocListEl = document.getElementById("md-ws-toc");
  var tocButtons = [];
  var statsEl = document.getElementById("md-ws-stats");

  function updateTocActive(idx) {
    for (var i = 0; i < tocButtons.length; i++) {
      var on = (i === idx);
      tocButtons[i].classList.toggle("active", on);
      if (on && tocListEl) {
        var el = tocButtons[i];
        var top = el.offsetTop;
        var bot = top + el.offsetHeight;
        if (top < tocListEl.scrollTop || bot > tocListEl.scrollTop + tocListEl.clientHeight) {
          el.scrollIntoView({ behavior: "instant", block: "nearest" });
        }
      }
    }
  }

  function updateStatsBar(pct) {
    if (!statsEl) { return; }
    var p = (typeof pct === "number") ? pct : (lastPct >= 0 ? lastPct : 0);
    statsEl.textContent = words + " \u5b57 \u00b7 " + readMin + " \u5206\u949f \u00b7 " + p + "%";
  }

  function notifyHost(method, params) {
    try {
      var wv = window.chrome && window.chrome.webview;
      if (wv) {
        wv.postMessage(JSON.stringify({
          __sumatraNotify: 1,
          method: method,
          params: JSON.stringify(params || [])
        }));
      }
    } catch (e) {}
  }

)JS"
R"JS(
  function initWorkspace() {
    var sidebar = document.getElementById("md-ws-sidebar");
    if (!sidebar) { return; }

    var toggleBtn = document.getElementById("md-ws-toggle");
    var crumbsEl = document.getElementById("md-ws-crumbs");
    var copyBtn = document.getElementById("md-ws-copy");
    var revealBtn = document.getElementById("md-ws-reveal");
    var themeSel = document.getElementById("md-ws-theme");
    var widthSel = document.getElementById("md-ws-width");
    var tocTitleEl = document.getElementById("md-ws-toc-title");
    var tocCountEl = document.getElementById("md-ws-toc-count");
    var filesTitleEl = document.getElementById("md-ws-files-title");
    var upBtn = document.getElementById("md-ws-up");
    var homeBtn = document.getElementById("md-ws-home");
    var refreshBtn = document.getElementById("md-ws-refresh");
    var dirForm = document.getElementById("md-ws-dirform");
    var dirPathEl = document.getElementById("md-ws-dirpath");
    var dirStatusEl = document.getElementById("md-ws-dirstatus");
    var filterInput = document.getElementById("md-ws-filter");
    var mdOnlyBtn = document.getElementById("md-ws-mdonly");
    var filesListEl = document.getElementById("md-ws-files");
    var hSplit = document.getElementById("md-ws-hsplit");
    var vSplit = document.getElementById("md-ws-vsplit");

    if (toggleBtn) { toggleBtn.title = "\u6298\u53e0/\u5c55\u5f00\u5de5\u4f5c\u533a (B)"; }
    if (copyBtn) { copyBtn.title = "\u590d\u5236\u6587\u4ef6\u8def\u5f84"; }
    if (revealBtn) { revealBtn.title = "\u5728\u8d44\u6e90\u7ba1\u7406\u5668\u4e2d\u663e\u793a"; }
    if (tocTitleEl) { tocTitleEl.textContent = "\u6587\u6863\u76ee\u5f55"; }
    if (filesTitleEl) { filesTitleEl.textContent = "\u6587\u4ef6\u4e0e\u76ee\u5f55"; }
    if (upBtn) { upBtn.title = "\u4e0a\u7ea7\u76ee\u5f55"; }
    if (homeBtn) { homeBtn.title = "\u56de\u5230\u5f53\u524d\u6587\u4ef6\u76ee\u5f55"; }
    if (refreshBtn) { refreshBtn.title = "\u5237\u65b0\u76ee\u5f55"; }
    dirPathEl.placeholder = "\u8f93\u5165\u6587\u4ef6\u6216\u76ee\u5f55\u8def\u5f84";
    dirPathEl.setAttribute("aria-label", dirPathEl.placeholder);
    dirForm.querySelector("button").title = "\u6253\u5f00\u6587\u4ef6\u6216\u8fdb\u5165\u76ee\u5f55";
    if (filterInput) { filterInput.placeholder = "\u7b5b\u9009\u6587\u4ef6..."; }
    if (mdOnlyBtn) {
      mdOnlyBtn.textContent = "MD";
      mdOnlyBtn.title = "\u4ec5\u770b Markdown";
    }
    if (themeSel) {
      themeSel.innerHTML =
        '<option value="auto">\u81ea\u52a8</option>' +
        '<option value="light">\u6d45\u8272</option>' +
        '<option value="sepia">\u62a4\u773c</option>' +
        '<option value="dark">\u6df1\u8272</option>';
    }
    if (widthSel) {
      widthSel.innerHTML =
        '<option value="840">\u9002\u4e2d</option>' +
        '<option value="1120">\u5bbd\u5c4f</option>' +
        '<option value="0">\u94fa\u6ee1</option>';
    }

    try {
      if (localStorage.getItem("sumatra.md.ws.collapsed") === "1") {
        document.body.classList.add("ws-collapsed");
      }
      var savedW = parseInt(localStorage.getItem("sumatra.md.ws.width") || "", 10);
      if (savedW >= 190 && savedW <= 560) {
        document.documentElement.style.setProperty("--ws-sidebar-w", savedW + "px");
      }
      var savedTocH = parseInt(localStorage.getItem("sumatra.md.ws.tocPct") || "", 10);
      if (savedTocH >= 15 && savedTocH <= 78) {
        document.documentElement.style.setProperty("--ws-toc-h", savedTocH + "%");
      }
    } catch (e) {}

    function setCollapsed(v) {
      document.body.classList.toggle("ws-collapsed", !!v);
      try { localStorage.setItem("sumatra.md.ws.collapsed", v ? "1" : "0"); } catch (e) {}
    }
    if (toggleBtn) {
      toggleBtn.addEventListener("click", function () {
        setCollapsed(!document.body.classList.contains("ws-collapsed"));
      });
    }
    document.addEventListener("keydown", function (e) {
      var tag = e.target && e.target.tagName ? e.target.tagName.toUpperCase() : "";
      if (e.key === "Escape" && e.target === filterInput) {
        if (filterInput.value) {
          filterInput.value = "";
          renderFiles();
        } else {
          filterInput.blur();
        }
        return;
      }
      if (e.ctrlKey || e.metaKey || e.altKey) { return; }
      if (tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT") { return; }
      if (e.key === "b" || e.key === "B" || e.key === "\\") {
        e.preventDefault();
        setCollapsed(!document.body.classList.contains("ws-collapsed"));
      }
    });

    if (tocCountEl) { tocCountEl.textContent = String(headings.length); }
    if (tocListEl) {
      tocListEl.innerHTML = "";
      tocButtons = [];
      if (headings.length === 0) {
        var emptyToc = document.createElement("div");
        emptyToc.className = "ws-empty";
        emptyToc.textContent = "\u6682\u65e0\u6807\u9898";
        tocListEl.appendChild(emptyToc);
      } else {
        var minLvl = 6;
        for (var k = 0; k < headings.length; k++) {
          var lvl = parseInt(headings[k].tagName.substring(1), 10) || 1;
          if (lvl < minLvl) { minLvl = lvl; }
        }
        headings.forEach(function (h) {
          var hLvl = parseInt(h.tagName.substring(1), 10) || 1;
          var btn = document.createElement("button");
          btn.type = "button";
          btn.className = "ws-toc-item";
          btn.style.paddingLeft = (8 + (hLvl - minLvl) * 12) + "px";
          var title = (h.textContent || "").trim() || ("H" + hLvl);
          btn.textContent = title;
          btn.title = title;
          btn.addEventListener("click", function () {
            h.scrollIntoView({ behavior: "instant", block: "start" });
            reportReaderState();
          });
          tocListEl.appendChild(btn);
          tocButtons.push(btn);
        });
      }
    }

    if (vSplit) {
      vSplit.addEventListener("mousedown", function (e) {
        e.preventDefault();
        vSplit.classList.add("dragging");
        function onMove(ev) {
          var w = Math.max(190, Math.min(540, ev.clientX));
          document.documentElement.style.setProperty("--ws-sidebar-w", w + "px");
        }
        function onUp(ev) {
          vSplit.classList.remove("dragging");
          document.removeEventListener("mousemove", onMove);
          document.removeEventListener("mouseup", onUp);
          var w = Math.max(190, Math.min(540, ev.clientX));
          try { localStorage.setItem("sumatra.md.ws.width", String(w)); } catch (ex) {}
        }
        document.addEventListener("mousemove", onMove);
        document.addEventListener("mouseup", onUp);
      });
    }
    if (hSplit) {
      hSplit.addEventListener("mousedown", function (e) {
        e.preventDefault();
        hSplit.classList.add("dragging");
        var rect = sidebar.getBoundingClientRect();
        function onMove(ev) {
          var pctH = Math.round(((ev.clientY - rect.top) / Math.max(1, rect.height)) * 100);
          pctH = Math.max(15, Math.min(78, pctH));
          document.documentElement.style.setProperty("--ws-toc-h", pctH + "%");
        }
        function onUp(ev) {
          hSplit.classList.remove("dragging");
          document.removeEventListener("mousemove", onMove);
          document.removeEventListener("mouseup", onUp);
          var pctH = Math.round(((ev.clientY - rect.top) / Math.max(1, rect.height)) * 100);
          pctH = Math.max(15, Math.min(78, pctH));
          try { localStorage.setItem("sumatra.md.ws.tocPct", String(pctH)); } catch (ex) {}
        }
        document.addEventListener("mousemove", onMove);
        document.addEventListener("mouseup", onUp);
      });
    }

    var curFile = "";
    var homeDir = "";
    var curDir = "";
    var parentDir = "";
    var activeRequest = null;
    var allEntries = [];
    var mdOnly = false;
    try { mdOnly = localStorage.getItem("sumatra.md.ws.mdOnly") === "1"; } catch (e) {}
    if (mdOnlyBtn) { mdOnlyBtn.classList.toggle("active", mdOnly); }

    function splitDirSegments(dirPath) {
      var segs = [];
      var root = dirPath.match(/^(\\\\\?\\UNC\\[^\\]+\\[^\\]+|\\\\[^\\]+\\[^\\]+|(?:\\\\\?\\)?[A-Za-z]:\\)/i);
      if (!root) { return segs; }
      var acc = root[0];
      var label = acc.replace(/^\\\\\?\\UNC\\/i, "\\\\").replace(/^\\\\\?\\/, "").replace(/\\$/, "");
      segs.push({ label: label, path: acc });
      dirPath.slice(acc.length).split("\\").forEach(function (part) {
        if (!part) { return; }
        acc += (acc.endsWith("\\") ? "" : "\\") + part;
        segs.push({ label: part, path: acc });
      });
      return segs;
    }

    function renderBreadcrumbs(filePath, dirPath, fileName) {
      if (!crumbsEl) { return; }
      crumbsEl.innerHTML = "";
      var segs = splitDirSegments(dirPath);
      segs.forEach(function (seg, idx) {
        if (idx > 0) {
          var s = document.createElement("span");
          s.className = "ws-crumb-sep";
          s.textContent = "/";
          crumbsEl.appendChild(s);
        }
        var b = document.createElement("button");
        b.type = "button";
        b.className = "ws-crumb";
        b.textContent = seg.label;
        b.title = seg.path;
        b.addEventListener("click", function () {
          if (document.body.classList.contains("ws-collapsed")) { setCollapsed(false); }
          loadDir(seg.path);
        });
        crumbsEl.appendChild(b);
      });
      if (fileName) {
        if (segs.length > 0) {
          var s2 = document.createElement("span");
          s2.className = "ws-crumb-sep";
          s2.textContent = "/";
          crumbsEl.appendChild(s2);
        }
        var cur = document.createElement("span");
        cur.className = "ws-crumb ws-crumb-cur";
        cur.textContent = fileName;
        cur.title = filePath || fileName;
        crumbsEl.appendChild(cur);
      }
      crumbsEl.scrollLeft = crumbsEl.scrollWidth;
    }

)JS"
R"JS(
    function renderFiles() {
      if (!filesListEl) { return; }
      var fragment = document.createDocumentFragment();
      var q = filterInput ? filterInput.value.trim().toLowerCase() : "";
      var shown = allEntries.filter(function (en) {
        if (mdOnly && !en.isDir && !en.isMd) { return false; }
        if (q && en.name.toLowerCase().indexOf(q) === -1) { return false; }
        return true;
      });
      if (shown.length === 0) {
        var emptyEl = document.createElement("div");
        emptyEl.className = "ws-empty";
        emptyEl.textContent = q || mdOnly ? "\u65e0\u5339\u914d\u9879" : "\u76ee\u5f55\u4e3a\u7a7a";
        filesListEl.replaceChildren(emptyEl);
        return;
      }
      shown.forEach(function (en) {
        var row = document.createElement("div");
        row.className = "ws-file-row" +
          (en.isDir ? " is-dir" : "") +
          (en.isMd ? " is-md" : "") +
          (en.isCurrent ? " current" : "");
        row.title = en.path + (en.isCurrent ? " (\u5f53\u524d)" : "");

        var icon = document.createElement("span");
        icon.className = "ws-file-icon";
        if (en.isDir) {
          icon.textContent = "\ud83d\udcc1";
        } else {
          var badge = (en.ext || "").replace(/^\./, "").toUpperCase();
          if (badge === "MARKDOWN") { badge = "MD"; }
          if (!badge) { badge = "FILE"; }
          icon.textContent = badge.substring(0, 4);
        }
        row.appendChild(icon);

        var nameEl = document.createElement("span");
        nameEl.className = "ws-file-name";
        nameEl.textContent = en.name;
        row.appendChild(nameEl);

        if (!en.isDir) {
          var winBtn = document.createElement("button");
          winBtn.type = "button";
          winBtn.className = "ws-file-openwin";
          winBtn.textContent = "\u29c9";
          winBtn.title = "\u5728\u65b0\u7a97\u53e3\u6253\u5f00";
          winBtn.addEventListener("click", function (ev) {
            ev.stopPropagation();
            notifyHost("mdOpenFile", [en.path, "window"]);
          });
          row.appendChild(winBtn);
        }

        function openEntry(ev) {
          if (en.isDir) {
            loadDir(en.path);
          } else {
            notifyHost("mdOpenFile", [en.path, ev.shiftKey ? "window" : "tab"]);
          }
        }
        row.tabIndex = 0;
        row.addEventListener("click", openEntry);
        row.addEventListener("keydown", function (ev) {
          if (ev.target === row && ev.key === "Enter") {
            openEntry(ev);
          }
        });
        fragment.appendChild(row);
      });
      filesListEl.replaceChildren(fragment);
    }

    function loadDir(dirPath, fromInput) {
      if (activeRequest) { activeRequest.abort(); }
      var request = new AbortController();
      activeRequest = request;
      var route = fromInput ? "path/" + encodeURIComponent(curDir) + "/" : "list/";
      var url = "https://sumatrapdf.markdown/_md_api/" + route + encodeURIComponent(dirPath || "") + ".json";
      dirStatusEl.textContent = "\u6b63\u5728\u52a0\u8f7d\u2026";
      filesListEl.setAttribute("aria-busy", "true");
      dirPathEl.removeAttribute("aria-invalid");

      fetch(url, { cache: "no-store", signal: request.signal }).then(function (r) {
        if (!r.ok) { throw new Error("Directory unavailable"); }
        return r.json();
      }).then(function (data) {
        if (activeRequest !== request) { return; }
        if (fromInput && data.openFile) {
          dirPathEl.value = curDir;
          dirStatusEl.textContent = "";
          notifyHost("mdOpenFile", [data.openFile, "tab"]);
          return;
        }
        if (!data.dir || !Array.isArray(data.entries)) { throw new Error("Invalid directory response"); }
        var dirChanged = data.dir !== curDir;
        curDir = data.dir;
        parentDir = data.parent || "";
        homeDir = data.fileDir || "";
        curFile = data.file || "";
        allEntries = data.entries;
        dirPathEl.value = curDir;
        dirPathEl.title = curDir;
        upBtn.disabled = !parentDir;
        homeBtn.disabled = !homeDir || homeDir === curDir;
        dirStatusEl.textContent = "";
        if (dirChanged) {
          filterInput.value = "";
          filesListEl.scrollTop = 0;
        }
        renderBreadcrumbs(curFile, curDir, curDir === homeDir ? curFile.split("\\").pop() : "");
        renderFiles();
      }).catch(function () {
        if (activeRequest !== request) { return; }
        dirPathEl.setAttribute("aria-invalid", "true");
        var message = fromInput ? "\u65e0\u6cd5\u6253\u5f00\u6b64\u8def\u5f84" : "\u65e0\u6cd5\u6253\u5f00\u76ee\u5f55";
        dirStatusEl.textContent = message + (dirPath ? " \u00b7 " + dirPath : "");
      }).finally(function () {
        if (activeRequest === request) {
          activeRequest = null;
          filesListEl.setAttribute("aria-busy", "false");
        }
      });
    }

    dirForm.addEventListener("submit", function (e) {
      e.preventDefault();
      var target = dirPathEl.value.trim();
      if (target) { loadDir(target, true); }
    });
    dirPathEl.addEventListener("keydown", function (e) {
      if (e.key === "Escape") {
        if (activeRequest) {
          activeRequest.abort();
          activeRequest = null;
          filesListEl.setAttribute("aria-busy", "false");
        }
        dirPathEl.value = curDir;
        dirPathEl.removeAttribute("aria-invalid");
        dirStatusEl.textContent = "";
      }
    });

    if (upBtn) {
      upBtn.addEventListener("click", function () {
        if (parentDir) { loadDir(parentDir); }
      });
    }
    if (homeBtn) {
      homeBtn.addEventListener("click", function () {
        if (homeDir) { loadDir(homeDir); }
      });
    }
    if (refreshBtn) {
      refreshBtn.addEventListener("click", function () {
        loadDir(curDir);
      });
    }
    if (filterInput) {
      filterInput.addEventListener("input", renderFiles);
    }
    if (mdOnlyBtn) {
      mdOnlyBtn.addEventListener("click", function () {
        mdOnly = !mdOnly;
        mdOnlyBtn.classList.toggle("active", mdOnly);
        try { localStorage.setItem("sumatra.md.ws.mdOnly", mdOnly ? "1" : "0"); } catch (e) {}
        renderFiles();
      });
    }
    if (copyBtn) {
      var origCopyHtml = copyBtn.innerHTML;
      copyBtn.addEventListener("click", function () {
        if (!curFile || !navigator.clipboard) { return; }
        navigator.clipboard.writeText(curFile).then(function () {
          copyBtn.textContent = "\u2713";
          copyBtn.title = "\u5df2\u590d\u5236";
          setTimeout(function () {
            copyBtn.innerHTML = origCopyHtml;
            copyBtn.title = "\u590d\u5236\u6587\u4ef6\u8def\u5f84";
          }, 1200);
        }).catch(function () {});
      });
    }
    if (revealBtn) {
      revealBtn.addEventListener("click", function () {
        if (curFile) { notifyHost("mdOpenFile", [curFile, "reveal"]); }
      });
    }

    var root = document.documentElement;
    function setReaderTheme(theme) {
      root.dataset.mdTheme = theme;
      themeSel.value = theme;
    }
    window.__sumatraSetMarkdownTheme = setReaderTheme;
    setReaderTheme(root.dataset.mdTheme);
    themeSel.addEventListener("change", function () {
      setReaderTheme(themeSel.value);
      notifyHost("mdSetPref", ["theme", themeSel.value]);
    });
    widthSel.value = root.dataset.mdWidth;
    widthSel.addEventListener("change", function () {
      var width = widthSel.value;
      notifyHost("mdSetPref", ["maxWidth", width]);
      root.style.setProperty("--md-max-width", width === "0" ? "none" : (width + "px"));
    });

    loadDir();
  }

  function reportReaderState() {
    var maxScroll = Math.max(1, document.documentElement.scrollHeight - window.innerHeight);
    var curY = window.scrollY || window.pageYOffset || 0;
    var pct = document.documentElement.scrollHeight <= window.innerHeight ? 100 : Math.min(100, Math.max(0, Math.round((curY / maxScroll) * 100)));
    var activeIdx = 0;
    for (var i = 0; i < headings.length; i++) {
      var rect = headings[i].getBoundingClientRect();
      if (rect.top <= 90) { activeIdx = i; } else { break; }
    }
    if (headings.length === 0) { activeIdx = -1; }
    if (pct === lastPct && activeIdx === lastHeading) { return; }
    lastPct = pct;
    lastHeading = activeIdx;
    updateTocActive(activeIdx);
    updateStatsBar(pct);
    try {
      var wv = window.chrome && window.chrome.webview;
      if (wv) {
        wv.postMessage(JSON.stringify({
          __sumatraNotify: 1,
          method: "mdState",
          params: JSON.stringify([words, readMin, pct, activeIdx])
        }));
      }
    } catch (e) {}
  }

  initWorkspace();
  updateStatsBar(0);
  window.addEventListener("scroll", function () {
    if (timer) { return; }
    timer = setTimeout(function () { timer = null; reportReaderState(); }, 80);
  }, { passive: true });
  window.addEventListener("resize", reportReaderState, { passive: true });
  reportReaderState();
  setTimeout(reportReaderState, 150);
})();
)JS";

Str CodeRunJs() {
    return Str(kMdReaderJs, (int)(sizeof(kMdReaderJs) - 1));
}

Str MdReaderRunJs() {
    return Str(kMdReaderJs, (int)(sizeof(kMdReaderJs) - 1));
}

Str MarkdownReaderTheme() {
    Str theme = gSettings ? gSettings->markdownUI.theme : Str{};
    for (Str valid : {StrL("light"), StrL("dark"), StrL("sepia")}) {
        if (str::EqI(theme, valid)) {
            return valid;
        }
    }
    return StrL("auto");
}

static void AppendThemeCss(str::Builder& css, Str theme) {
    Color bgCol;
    Color txtCol = ThemePageRenderColors(bgCol);
    bool dark = !IsLightColor(bgCol);
    bool isDefault = (bgCol == kColWhite) && (txtCol == kColBlack);

    TempStr bg;
    Str fg, link, muted, border, codeBg, codeBorder, tableAlt, markBg, markFg;
    if (str::EqI(theme, StrL("light"))) {
        dark = false;
        bg = str::DupTemp(StrL("#ffffff"));
        fg = StrL("#1f2328");
        link = StrL("#0969da");
        muted = StrL("#57606a");
        border = StrL("#d0d7de");
        codeBg = StrL("#f6f8fa");
        codeBorder = StrL("#e5e9ef");
        tableAlt = StrL("#f6f8fa");
        markBg = StrL("#fff8c5");
        markFg = fg;
    } else if (str::EqI(theme, StrL("dark"))) {
        dark = true;
        bg = str::DupTemp(StrL("#0d1117"));
        fg = StrL("#e6edf3");
        link = StrL("#4493f8");
        muted = StrL("#9198a1");
        border = StrL("#30363d");
        codeBg = StrL("#161b22");
        codeBorder = StrL("#282e36");
        tableAlt = StrL("#161b22");
        markBg = StrL("#e6c229");
        markFg = StrL("#1f2328");
    } else if (str::EqI(theme, StrL("sepia"))) {
        dark = false;
        bg = str::DupTemp(StrL("#f4ecd8"));
        fg = StrL("#3b3024");
        link = StrL("#8b4513");
        muted = StrL("#6f5e4d");
        border = StrL("#d8cbb0");
        codeBg = StrL("#ebe0c7");
        codeBorder = StrL("#ded1b5");
        tableAlt = StrL("#efe5cf");
        markBg = StrL("#ffe58f");
        markFg = fg;
    } else {
        bg = ColorToCssTemp(bgCol);
        fg = isDefault ? StrL("#1f2328") : ColorToCssTemp(txtCol);
        link = dark ? StrL("#4493f8") : StrL("#0969da");
        muted = dark ? StrL("#9198a1") : StrL("#57606a");
        border = isDefault ? StrL("#d0d7de") : ColorToCssTemp(AccentColor(bgCol, 25));
        codeBg = isDefault ? StrL("#f6f8fa") : ColorToCssTemp(AccentColor(bgCol, 8));
        codeBorder = isDefault ? StrL("#e5e9ef") : border;
        tableAlt = isDefault ? StrL("#f6f8fa") : ColorToCssTemp(AccentColor(bgCol, 4));
        markBg = dark ? StrL("#e6c229") : StrL("#fff8c5");
        markFg = dark ? StrL("#1f2328") : fg;
    }

    TempStr cssVars = fmt(
        "--bg:%s; --fg:%s; --link:%s; --muted:%s; --border:%s; --code-bg:%s; --code-border:%s; --table-alt:%s; "
        "--mark:%s; --mark-fg:%s;",
        bg, fg, link, muted, border, codeBg, codeBorder, tableAlt, markBg, markFg);
    Str syntax = dark ? StrL(
                            "--syntax-comment:#8b949e; --syntax-keyword:#ff7b72; --syntax-string:#a5d6ff; "
                            "--syntax-constant:#79c0ff; --syntax-function:#d2a8ff; --syntax-type:#d2a8ff; "
                            "--syntax-variable:#ffa657; --syntax-tag:#7ee787;")
                      : StrL(
                            "--syntax-comment:#6e7781; --syntax-keyword:#cf222e; --syntax-string:#0a3069; "
                            "--syntax-constant:#0550ae; --syntax-function:#8250df; --syntax-type:#8250df; "
                            "--syntax-variable:#953800; --syntax-tag:#116329;");
    css.Append(fmt(":root[data-md-theme=\"%s\"] { %s %s }\n", theme, cssVars, syntax));
}

static int MarkdownReaderWidth() {
    return (gSettings && gSettings->markdownUI.maxWidth >= 0) ? gSettings->markdownUI.maxWidth : 840;
}

static TempStr MarkdownPageCssTemp() {
    int maxW = MarkdownReaderWidth();
    TempStr maxWidthCss = (maxW == 0) ? str::DupTemp(StrL("none")) : fmt("%dpx", maxW);
    int fontPx = (gSettings && gSettings->markdownUI.fontSize >= 10 && gSettings->markdownUI.fontSize <= 48)
                     ? gSettings->markdownUI.fontSize
                     : 16;
    float lh = (gSettings && gSettings->markdownUI.lineHeight >= 1.0f && gSettings->markdownUI.lineHeight <= 3.0f)
                   ? gSettings->markdownUI.lineHeight
                   : 1.65f;
    Str customFont = gSettings ? gSettings->markdownUI.fontName : Str{};
    TempStr fontCss = len(customFont) > 0
                          ? fmt("\"%s\", -apple-system, BlinkMacSystemFont, \"Segoe UI\", sans-serif", customFont)
                          : str::DupTemp(StrL("-apple-system, BlinkMacSystemFont, \"Segoe UI\", \"Microsoft YaHei UI\", \"PingFang SC\", Helvetica, Arial, sans-serif"));

    str::Builder css;
    css.Append(fmt(":root { --md-max-width:%s; --md-font-size:%dpx; --md-line-height:%.2f; --md-font:%s; }\n",
                   maxWidthCss, fontPx, lh, fontCss));
    for (Str theme : {StrL("auto"), StrL("light"), StrL("dark"), StrL("sepia")}) {
        AppendThemeCss(css, theme);
    }
    css.Append(Str(kMarkdownPageCssBody));
    return ToStrTemp(css);
}

// Markdown pages are exposed to WebView2 as generated .html resources. Keep
// relative links on that virtual resource graph instead of navigating to the
// source .md name.
static TempStr MarkdownLinkToHtmlTemp(Str url) {
    if (len(url) == 0 || url.s[0] == '#' || str::StartsWith(url, StrL("//"))) {
        return {};
    }

    Str path;
    str::CutChar(url, '?', &path, nullptr);
    str::CutChar(path, '#', &path, nullptr);
    if (str::ContainsChar(path, ':')) {
        return {};
    }

    Str ext = FindFileExt(path, kMarkdownExtensions);
    if (len(ext) == 0) {
        return {};
    }

    Str base(path.s, len(path) - len(ext));
    Str suffix(url.s + len(path), len(url) - len(path));
    return fmt("%s.html%s", base, suffix);
}

// Page.md next to the current note. ".md"/".markdown" is stripped and added
// back so RewriteMarkdownLinks can turn it into the virtual .html page.
// Another extension (Photo.png) is not a note. ".." would leave the folder.
static bool WikilinkNormalizePage(Str* page) {
    if (str::EndsWithI(*page, StrL(".markdown"))) {
        page->len -= 9;
    } else if (str::EndsWithI(*page, StrL(".md"))) {
        page->len -= 3;
    } else {
        Str last = *page;
        for (int i = 0; i < len(*page); i++) {
            if (page->s[i] == '/') {
                last = Str(page->s + i + 1, len(*page) - i - 1);
            }
        }
        for (int i = 1; i < len(last); i++) {
            if (last.s[i] == '.') {
                return false;
            }
        }
    }
    return len(*page) > 0;
}

static Str WikilinkLastSeg(Str page) {
    int start = 0;
    for (int i = 0; i < len(page); i++) {
        if (page.s[i] == '/') {
            start = i + 1;
        }
    }
    return Str(page.s + start, len(page) - start);
}

static bool WikilinkAppendPage(str::Builder& url, Str page) {
    bool any = false;
    int start = 0;
    for (int i = 0; i <= len(page); i++) {
        if (i < len(page) && page.s[i] != '/') {
            continue;
        }
        Str seg(page.s + start, i - start);
        start = i + 1;
        if (str::Eq(seg, StrL("."))) {
            continue;
        }
        if (len(seg) == 0 || str::Eq(seg, StrL(".."))) {
            return false;
        }
        if (any && !url.AppendChar('/')) {
            return false;
        }
        if (!url.Append(seg)) {
            return false;
        }
        any = true;
    }
    return any && url.Append(StrL(".md"));
}

static bool WikilinkAppendHeading(str::Builder& url, Str heading) {
    str::TrimWsBoth(heading);
    if (len(heading) == 0) {
        return false;
    }
    Str slug = MarkdownHeadingSlug(heading);
    bool ok = len(slug) > 0 && url.AppendChar('#') && url.Append(slug);
    str::Free(slug);
    return ok;
}

// [[Page]], [[Page#Heading]], [[#Heading]], [[Page|alias]]. The brackets are
// plain text to cmark (and split across nodes until consolidated), so this is
// not an inline syntax extension. ![[embed]] stays text. Formatting inside
// the brackets splits the text run and is left unchanged.
static bool FillWikilink(Str inner, str::Builder& url, str::Builder& label) {
    str::TrimWsBoth(inner);
    if (len(inner) == 0 || str::ContainsChar(inner, '\n') || str::ContainsChar(inner, '\r') ||
        str::Contains(inner, StrL("#^"))) {
        return false;
    }
    Str target = inner;
    Str alias;
    if (str::CutChar(inner, '|', &target, &alias)) {
        str::TrimWsBoth(target);
        str::TrimWsBoth(alias);
    }
    if (len(target) == 0 || str::ContainsChar(target, ':') || str::ContainsChar(target, '\\') ||
        str::ContainsChar(target, '?') || str::ContainsChar(target, '*') || str::ContainsChar(target, '"') ||
        str::ContainsChar(target, '<') || str::ContainsChar(target, '>')) {
        return false;
    }

    if (target.s[0] == '#') {
        Str heading(target.s + 1, target.len - 1);
        str::TrimWsBoth(heading);
        if (!WikilinkAppendHeading(url, heading)) {
            return false;
        }
        return label.Append(len(alias) ? alias : heading);
    }

    Str page = target;
    Str heading;
    if (str::CutChar(target, '#', &page, &heading)) {
        str::TrimWsBoth(page);
        str::TrimWsBoth(heading);
    }
    if (len(page) == 0 || page.s[0] == '/' || !WikilinkNormalizePage(&page) || !WikilinkAppendPage(url, page)) {
        return false;
    }
    if (len(heading) > 0 && !WikilinkAppendHeading(url, heading)) {
        return false;
    }
    return label.Append(len(alias) ? alias : WikilinkLastSeg(page));
}

static cmark_node* WikilinkTextNode(Str s) {
    if (len(s) == 0) {
        return nullptr;
    }
    cmark_node* node = cmark_node_new(CMARK_NODE_TEXT);
    if (!node || !cmark_node_set_literal(node, CStrTemp(s))) {
        cmark_node_free(node);
        return nullptr;
    }
    return node;
}

static cmark_node* WikilinkLinkNode(Str url, Str label) {
    cmark_node* link = cmark_node_new(CMARK_NODE_LINK);
    cmark_node* text = WikilinkTextNode(label);
    if (!link || !text || !cmark_node_set_url(link, CStrTemp(url)) || !cmark_node_append_child(link, text)) {
        if (text && (!link || cmark_node_parent(text) != link)) {
            cmark_node_free(text);
        }
        cmark_node_free(link);
        return nullptr;
    }
    return link;
}

static bool WikilinkInsideLink(cmark_node* node) {
    for (cmark_node* parent = cmark_node_parent(node); parent; parent = cmark_node_parent(parent)) {
        cmark_node_type type = cmark_node_get_type(parent);
        if (type == CMARK_NODE_LINK || type == CMARK_NODE_IMAGE) {
            return true;
        }
    }
    return false;
}

static void RewriteWikilinkNode(cmark_node* text) {
    if (WikilinkInsideLink(text)) {
        return;
    }
    const char* lit = cmark_node_get_literal(text);
    if (!lit) {
        return;
    }
    int n = (int)strlen(lit);
    bool has = false;
    for (int i = 0; i + 1 < n; i++) {
        if (lit[i] == '[' && lit[i + 1] == '[') {
            has = true;
            break;
        }
    }
    if (!has) {
        return;
    }

    Vec<cmark_node*> nodes;
    int i = 0;
    int plain = 0;
    bool any = false;
    auto drop = [&]() {
        for (cmark_node* node : nodes) {
            cmark_node_free(node);
        }
    };
    while (i + 1 < n) {
        if (lit[i] != '[' || lit[i + 1] != '[') {
            i++;
            continue;
        }
        if (i > 0 && lit[i - 1] == '!') {
            i += 2;
            continue;
        }
        int close = -1;
        for (int j = i + 2; j + 1 < n; j++) {
            if (lit[j] == '\n' || lit[j] == '\r') {
                break;
            }
            if (lit[j] == ']' && lit[j + 1] == ']') {
                close = j;
                break;
            }
        }
        if (close < 0) {
            i += 2;
            continue;
        }
        str::Builder url;
        str::Builder label;
        if (!FillWikilink(Str(lit + i + 2, close - (i + 2)), url, label)) {
            i += 2;
            continue;
        }
        if (i > plain) {
            cmark_node* lead = WikilinkTextNode(Str(lit + plain, i - plain));
            if (!lead) {
                drop();
                return;
            }
            VecAppend(nodes, lead);
        }
        cmark_node* link = WikilinkLinkNode(ToStr(url), ToStr(label));
        if (!link) {
            drop();
            return;
        }
        VecAppend(nodes, link);
        any = true;
        i = close + 2;
        plain = i;
    }
    if (!any) {
        drop();
        return;
    }
    if (plain < n) {
        cmark_node* tail = WikilinkTextNode(Str(lit + plain, n - plain));
        if (!tail) {
            drop();
            return;
        }
        VecAppend(nodes, tail);
    }
    for (cmark_node* node : nodes) {
        if (!cmark_node_insert_before(text, node)) {
            cmark_node_free(node);
        }
    }
    cmark_node_free(text);
}

static void RewriteWikilinks(cmark_node* doc) {
    Vec<cmark_node*> texts;
    VisitMarkdownNodes(doc, CMARK_NODE_TEXT, [&](cmark_node* node) { VecAppend(texts, node); });
    for (cmark_node* node : texts) {
        RewriteWikilinkNode(node);
    }
}

// Rewrite leading "../" relative links/images to "_up/<k>/..." so Chromium does
// not strip parent segments before requesting from kMdVirtualHost.
static TempStr RewriteRelativeUpUrlTemp(Str url, bool convertMdToHtml) {
    if (len(url) == 0 || url.s[0] == '#' || url.s[0] == '/' || str::StartsWith(url, StrL("//"))) {
        return {};
    }
    Str pathOnly;
    str::CutChar(url, '?', &pathOnly, nullptr);
    str::CutChar(pathOnly, '#', &pathOnly, nullptr);
    if (str::ContainsChar(pathOnly, ':')) {
        return {};
    }

    TempStr norm = str::ReplaceTemp(url, StrL("\\"), StrL("/"));
    int ups = 0;
    Str rest = norm;
    while (str::StartsWith(rest, StrL("../"))) {
        ups++;
        rest = Str(rest.s + 3, len(rest) - 3);
        if (ups > 8) {
            return {};
        }
    }
    if (ups == 0) {
        return convertMdToHtml ? MarkdownLinkToHtmlTemp(url) : TempStr{};
    }
    if (convertMdToHtml) {
        TempStr htmlRest = MarkdownLinkToHtmlTemp(rest);
        if (htmlRest) {
            rest = htmlRest;
        }
    }
    return fmt("_up/%d/%s", ups, rest);
}

static void RewriteMarkdownLinks(cmark_node* doc) {
    VisitMarkdownNodes(doc, CMARK_NODE_LINK, [](cmark_node* node) {
        const char* url = cmark_node_get_url(node);
        if (!url) {
            return;
        }
        TempStr rewritten = RewriteRelativeUpUrlTemp(Str(url), true);
        if (rewritten) {
            cmark_node_set_url(node, CStrTemp(rewritten));
        }
    });
    VisitMarkdownNodes(doc, CMARK_NODE_IMAGE, [](cmark_node* node) {
        const char* url = cmark_node_get_url(node);
        if (!url) {
            return;
        }
        TempStr rewritten = RewriteRelativeUpUrlTemp(Str(url), false);
        if (rewritten) {
            cmark_node_set_url(node, CStrTemp(rewritten));
        }
    });
}

static bool IsSafeAnchorId(Str id) {
    if (len(id) == 0) {
        return false;
    }
    for (int i = 0; i < id.len; i++) {
        char c = id.s[i];
        bool isAlphaNum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!isAlphaNum && c != '-' && c != '_' && c != ':' && c != '.') {
            return false;
        }
    }
    return true;
}

static bool ParseSafeAnchor(Str html, Str suffix, Str* idOut) {
    str::TrimWsBoth(html);
    Str prefix = StrL("<a id=\"");
    if (!str::TrimPrefix(html, prefix) || !str::EndsWith(html, suffix)) {
        return false;
    }
    Str id(html.s, html.len - suffix.len);
    if (!IsSafeAnchorId(id)) {
        return false;
    }
    *idOut = id;
    return true;
}

static bool InsertSafeAnchorBefore(cmark_node* target, cmark_node_type type, Str id) {
    cmark_node* node = cmark_node_new(type);
    if (!node) {
        return false;
    }
    TempStr html = fmt("<a id=\"%s\"></a>", id);
    if (!cmark_node_set_on_enter(node, CStrTemp(html)) || !cmark_node_insert_before(target, node)) {
        cmark_node_free(node);
        return false;
    }
    return true;
}

// cmark's safe renderer drops all raw HTML. Preserve empty anchors with a
// strictly validated id so links in generated reports keep working without
// enabling arbitrary HTML in WebView2.
static void PreserveSafeEmptyAnchors(cmark_node* parent) {
    for (cmark_node* node = cmark_node_first_child(parent); node;) {
        cmark_node* next = cmark_node_next(node);
        cmark_node_type type = cmark_node_get_type(node);
        if (type != CMARK_NODE_HTML_BLOCK && type != CMARK_NODE_HTML_INLINE) {
            PreserveSafeEmptyAnchors(node);
            node = next;
            continue;
        }

        Str raw = CmarkLiteral(node);
        Str id;
        cmark_node* close = nullptr;
        bool matched = ParseSafeAnchor(raw, StrL("\"></a>"), &id);
        if (!matched && type == CMARK_NODE_HTML_INLINE && ParseSafeAnchor(raw, StrL("\">"), &id) && next &&
            cmark_node_get_type(next) == CMARK_NODE_HTML_INLINE) {
            Str closeRaw = CmarkLiteral(next);
            str::TrimWsBoth(closeRaw);
            if (str::Eq(closeRaw, StrL("</a>"))) {
                close = next;
                next = cmark_node_next(close);
                matched = true;
            }
        }
        if (matched) {
            cmark_node_type customType =
                type == CMARK_NODE_HTML_BLOCK ? CMARK_NODE_CUSTOM_BLOCK : CMARK_NODE_CUSTOM_INLINE;
            if (InsertSafeAnchorBefore(node, customType, id)) {
                cmark_node_free(node);
                if (close) {
                    cmark_node_free(close);
                }
            }
        }
        node = next;
    }
}

// Give headings anchors with the TOC's slugs so links like "#intr_state"
// reach their headings through cmark's safe renderer (#5883).
static void AddHeadingAnchors(cmark_node* doc) {
    for (cmark_node* node = cmark_node_first_child(doc); node; node = cmark_node_next(node)) {
        if (cmark_node_get_type(node) != CMARK_NODE_HEADING) {
            continue;
        }
        Str title = ExtractHeadingTitle(node);
        if (len(title) == 0) {
            continue;
        }
        Str slug = MarkdownHeadingSlug(title);
        if (slug) {
            InsertSafeAnchorBefore(node, CMARK_NODE_CUSTOM_BLOCK, slug);
        }
        str::Free(slug);
        str::Free(title);
    }
}

static char* MarkdownToHtmlBody(Str markdown, int options = CMARK_OPT_DEFAULT) {
    if (len(markdown) == 0) {
        return nullptr;
    }

    cmark_parser* parser = CreateMarkdownParser(markdown);
    cmark_node* doc = cmark_parser_finish(parser);
    if (!doc) {
        cmark_parser_free(parser);
        return nullptr;
    }

    // [[Page]] is several text nodes ([ [ Page ] ]) until they are joined.
    cmark_consolidate_text_nodes(doc);
    RewriteWikilinks(doc);
    RewriteMarkdownLinks(doc);
    PreserveSafeEmptyAnchors(doc);
    AddHeadingAnchors(doc);

    // Render before cmark_parser_free(); the extensions list is owned by the parser.
    cmark_llist* extensions = cmark_parser_get_syntax_extensions(parser);
    char* body = cmark_render_html(doc, options, extensions);
    cmark_parser_free(parser);
    cmark_node_free(doc);
    return body;
}

static void AppendFrontMatterCard(str::Builder& out, const Vec<MdFrontMatterEntry>& entries) {
    if (len(entries) == 0) {
        return;
    }
    out.Append(StrL("<details class=\"md-frontmatter\"><summary>Document Metadata</summary><table class=\"md-fm-table\">"));
    for (const MdFrontMatterEntry& e : entries) {
        out.Append(StrL("<tr><th>"));
        AppendHtmlEscaped(out, e.key);
        out.Append(StrL("</th><td>"));
        AppendHtmlEscaped(out, e.val);
        out.Append(StrL("</td></tr>"));
    }
    out.Append(StrL("</table></details>\n"));
}

static void FreeFrontMatterEntries(Vec<MdFrontMatterEntry>& entries) {
    for (MdFrontMatterEntry& e : entries) {
        str::Free(e.key);
        str::Free(e.val);
    }
    VecReset(entries);
}

// Convert markdown source to a full HTML page for the dedicated Markdown reader view.
Str MarkdownToHtmlPage(Str markdown) {
    Str mdBody = markdown;
    Vec<MdFrontMatterEntry> fmEntries;
    Str fmTitle;
    ExtractYamlFrontMatter(markdown, &mdBody, &fmEntries, &fmTitle);
    str::Free(fmTitle);

    bool useMath = !gSettings || gSettings->markdownUI.enableMath;
    str::Builder protectedMd;
    Vec<ProtectedMath> mathTokens;
    Str parseInput = mdBody;
    if (useMath) {
        ProtectMathRegions(mdBody, protectedMd, mathTokens);
        parseInput = ToStr(protectedMd);
    }

    // raw HTML is kept; tagfilter and kMarkdownCsp keep it from running script
    int options = CMARK_OPT_DEFAULT | CMARK_OPT_UNSAFE;
    if (gSettings && gSettings->markdownUI.preserveLineBreaks) {
        options |= CMARK_OPT_HARDBREAKS;
    }
    char* body = MarkdownToHtmlBody(parseInput, options);

    str::Builder restored;
    int mathCount = 0;
    if (body) {
        RestoreMathTokens(Str(body), mathTokens, restored, &mathCount);
        cmark_mem* mem = cmark_get_default_mem_allocator();
        mem->free(body);
    }
    FreeProtectedMath(mathTokens);

    str::Builder calloutHtml;
    TransformCallouts(ToStr(restored), calloutHtml);

    str::Builder bodyHtml;
    CodeBlockCounts counts = RewriteCodeBlocks(bodyHtml, ToStr(calloutHtml));
    counts.math = mathCount;

    str::Builder html;
    html.Append(fmt("<!DOCTYPE html><html data-md-theme=\"%s\" data-md-width=\"%d\">",
                    MarkdownReaderTheme(), MarkdownReaderWidth()));
    html.Append(
        StrL("<head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"));
    html.Append(Str(kMarkdownCsp, (int)(sizeof(kMarkdownCsp) - 1)));
    if (counts.math > 0) {
        html.Append(Str(kKatexCssTag, (int)(sizeof(kKatexCssTag) - 1)));
    }
    html.Append(StrL("<style>"));
    html.Append(Str(MarkdownPageCssTemp()));
    html.Append(StrL("</style></head><body class=\"md-ws-enabled\">"));
    html.Append(StrL(
        "<header id=\"md-ws-topbar\">"
        "<button id=\"md-ws-toggle\" class=\"ws-btn\" type=\"button\">&#9776;</button>"
        "<nav id=\"md-ws-crumbs\"></nav>"
        "<button id=\"md-ws-copy\" class=\"ws-btn\" type=\"button\">&#128203;</button>"
        "<button id=\"md-ws-reveal\" class=\"ws-btn\" type=\"button\">&#128194;</button>"
        "<div class=\"ws-topbar-right\">"
        "<span id=\"md-ws-stats\"></span>"
        "<select id=\"md-ws-width\" class=\"ws-select\" aria-label=\"Width\"></select>"
        "<select id=\"md-ws-theme\" class=\"ws-select\" aria-label=\"Theme\"></select>"
        "</div>"
        "</header>"
        "<aside id=\"md-ws-sidebar\">"
        "<section id=\"md-ws-toc-pane\" class=\"ws-pane\">"
        "<div class=\"ws-pane-hdr\">"
        "<span class=\"ws-pane-title\"><span id=\"md-ws-toc-title\">Outline</span><span id=\"md-ws-toc-count\" class=\"ws-badge\">0</span></span>"
        "</div>"
        "<div id=\"md-ws-toc\" class=\"ws-scroll\"></div>"
        "</section>"
        "<div id=\"md-ws-hsplit\"></div>"
        "<section id=\"md-ws-files-pane\" class=\"ws-pane\">"
        "<div class=\"ws-pane-hdr\">"
        "<span id=\"md-ws-files-title\" class=\"ws-pane-title\">Files</span>"
        "<div class=\"ws-pane-actions\">"
        "<button id=\"md-ws-up\" class=\"ws-btn\" type=\"button\" disabled>&#8593;</button>"
        "<button id=\"md-ws-home\" class=\"ws-btn\" type=\"button\" disabled>&#8982;</button>"
        "<button id=\"md-ws-refresh\" class=\"ws-btn\" type=\"button\">&#8635;</button>"
        "</div>"
        "</div>"
        "<div class=\"ws-dir-bar\">"
        "<form id=\"md-ws-dirform\" class=\"ws-filter-row\">"
        "<input id=\"md-ws-dirpath\" type=\"text\" autocomplete=\"off\" spellcheck=\"false\">"
        "<button class=\"ws-btn\" type=\"submit\">&#8629;</button>"
        "</form>"
        "<div id=\"md-ws-dirstatus\" class=\"ws-dir-status\" role=\"status\"></div>"
        "<div class=\"ws-filter-row\">"
        "<input id=\"md-ws-filter\" type=\"text\" autocomplete=\"off\">"
        "<button id=\"md-ws-mdonly\" class=\"ws-btn\" type=\"button\">MD</button>"
        "</div>"
        "</div>"
        "<div id=\"md-ws-files\" class=\"ws-scroll\"></div>"
        "</section>"
        "<div id=\"md-ws-vsplit\"></div>"
        "</aside>"
        "<div class=\"md-ws-main\"><main class=\"md-article\">"));
    if (!gSettings || gSettings->markdownUI.showFrontMatter) {
        AppendFrontMatterCard(html, fmEntries);
    }
    FreeFrontMatterEntries(fmEntries);
    html.Append(ToStr(bodyHtml));
    html.Append(StrL("</main></div>"));

    if (counts.mermaid > 0) {
        html.Append(Str(kMermaidBootstrap, (int)(sizeof(kMermaidBootstrap) - 1)));
    }
    if (counts.withLang > 0) {
        html.Append(Str(kCodeHighlightScript, (int)(sizeof(kCodeHighlightScript) - 1)));
    }
    if (counts.math > 0) {
        html.Append(Str(kKatexScripts, (int)(sizeof(kKatexScripts) - 1)));
    }
    html.Append(Str(kMdReaderScript, (int)(sizeof(kMdReaderScript) - 1)));
    html.Append(StrL("</body></html>"));

    return html.TakeStr();
}

bool MarkdownToc_UnitTestHtmlLinks() {
    // GitHub's slug rules: '_' survives, punctuation is dropped, each space
    // becomes its own '-'. Generated register docs link to "#intr_state" and
    // "#adc_intr_ctl--trans_en" (#5883).
    struct {
        Str title;
        Str want;
    } slugs[] = {
        {StrL("INTR_STATE"), StrL("intr_state")},
        {StrL("adc_chn0_filter_ctl"), StrL("adc_chn0_filter_ctl")},
        {StrL("adc_intr_ctl . TRANS_EN"), StrL("adc_intr_ctl--trans_en")},
        {StrL("Hello World! (again)"), StrL("hello-world-again")},
        {StrL("Advanced options / settings"), StrL("advanced-options--settings")},
        {StrL("  padded  "), StrL("padded")},
        {StrL("\t\r\nPadded\t\r\n"), StrL("padded")},
        {StrL("\v hello \f"), StrL("-hello-")},
        {StrL("ÄCAFÉ 😀"), StrL("ÄcafÉ-😀")},
        {StrL("\xc3X\xa9"), StrL("\xc3x\xa9")},
    };
    for (auto& t : slugs) {
        Str slug = MarkdownHeadingSlug(t.title);
        bool ok = str::Eq(slug, t.want);
        str::Free(slug);
        if (!ok) {
            return false;
        }
    }

    // headings get an anchor with that slug, so "#intr_state" has a target
    Str headings = StrL("## INTR_STATE\n\ntext\n\n### adc_intr_ctl . TRANS_EN\n\nmore\n");
    char* headingsHtml = MarkdownToHtmlBody(headings);
    if (!headingsHtml) {
        return false;
    }
    Str hh(headingsHtml);
    bool headingAnchorsOk = str::Contains(hh, StrL("<a id=\"intr_state\"></a>")) &&
                            str::Contains(hh, StrL("<a id=\"adc_intr_ctl--trans_en\"></a>"));
    cmark_get_default_mem_allocator()->free(headingsHtml);
    if (!headingAnchorsOk) {
        return false;
    }

    TempStr url = MarkdownLinkToHtmlTemp(StrL("other.md"));
    if (!str::Eq(url, StrL("other.html"))) {
        return false;
    }
    url = MarkdownLinkToHtmlTemp(StrL("sub/page.markdown#heading"));
    if (!str::Eq(url, StrL("sub/page.html#heading"))) {
        return false;
    }
    url = MarkdownLinkToHtmlTemp(StrL("UPPER.MD?x=1#part"));
    if (!str::Eq(url, StrL("UPPER.html?x=1#part"))) {
        return false;
    }
    bool linksOk = len(MarkdownLinkToHtmlTemp(StrL("https://example.com/readme.md"))) == 0 &&
                   len(MarkdownLinkToHtmlTemp(StrL("//example.com/readme.md"))) == 0 &&
                   len(MarkdownLinkToHtmlTemp(StrL("#heading"))) == 0;

    Str markdown = StrL(
        "<a id=\"finding-14\"></a>\n\n"
        "before <a id=\"inline-anchor\"></a> after\n\n"
        "<a id=\"bad\" onclick=\"alert(1)\"></a>\n\n"
        "<script>alert(2)</script>\n");
    char* body = MarkdownToHtmlBody(markdown);
    if (!body) {
        return false;
    }
    Str html(body);
    bool anchorsOk = str::Contains(html, StrL("<a id=\"finding-14\"></a>")) &&
                     str::Contains(html, StrL("<a id=\"inline-anchor\"></a>")) &&
                     !str::Contains(html, StrL("onclick")) && !str::Contains(html, StrL("<script>"));
    cmark_mem* mem = cmark_get_default_mem_allocator();
    mem->free(body);
    return linksOk && anchorsOk;
}

bool MarkdownToc_UnitTestHtmlHeadings() {
    Str html = StrL(
        "<!DOCTYPE html><html><body>\n"
        "<h1 id=\"intro\">Introduction</h1>\n"
        "<p>ignored</p>\n"
        "<h2 id=\"details\">Details &amp; Notes</h2>\n"
        "<h3>No Id Here</h3>\n"
        "<h2 id=\"more\">More <em>emphasis</em></h2>\n"
        "</body></html>");
    Vec<MarkdownHeadingItem> hs;
    ParseHtmlHeadingsData(html, hs);

    struct {
        Str title;
        Str anchor;
        int level;
    } want[] = {
        {StrL("Introduction"), StrL("intro"), 1},
        {StrL("Details & Notes"), StrL("details"), 2}, // &amp; decoded
        {StrL("No Id Here"), StrL(""), 3},             // no id -> empty anchor
        {StrL("More emphasis"), StrL("more"), 2},      // nested inline text kept
    };
    bool ok = (len(hs) == (int)dimof(want));
    for (int i = 0; ok && i < len(hs); i++) {
        MarkdownHeadingItem& h = hs[i];
        Str anchor = h.anchor ? h.anchor : StrL("");
        ok = str::Eq(h.title, want[i].title) && str::Eq(anchor, want[i].anchor) && (h.level == want[i].level);
    }
    for (MarkdownHeadingItem& h : hs) {
        str::Free(h.title);
        str::Free(h.anchor);
    }
    return ok;
}

// ```mermaid fences become <pre class="mermaid">; the page path also injects
// pele.min.js when any were rewritten (#5927). Avoid MarkdownToHtmlPage here
// — it needs a live theme for CSS (not set up in -unit-tests).
bool MarkdownToc_UnitTestMermaid() {
    Str md = StrL("before\n\n```mermaid\nflowchart TD\n    A --> B\n```\n\nafter\n");
    char* body = MarkdownToHtmlBody(md);
    if (!body) {
        return false;
    }
    str::Builder rewritten;
    CodeBlockCounts n = RewriteCodeBlocks(rewritten, Str(body));
    cmark_get_default_mem_allocator()->free(body);
    Str html = ToStr(rewritten);
    bool ok = (n.mermaid == 1) && (n.withLang == 0) && str::Contains(html, StrL("<pre class=\"mermaid\">")) &&
              str::Contains(html, StrL("flowchart TD")) && !str::Contains(html, StrL("language-mermaid"));

    // other language fences keep their class and get a data-lang label (#6433);
    // fences without a language are only counted
    body = MarkdownToHtmlBody(StrL("```js\nnot mermaid\n```\n\n```\nplain\n```\n"));
    if (!body) {
        return false;
    }
    str::Builder plainB;
    CodeBlockCounts nPlain = RewriteCodeBlocks(plainB, Str(body));
    cmark_get_default_mem_allocator()->free(body);
    Str plain = ToStr(plainB);
    ok = ok && (nPlain.mermaid == 0) && (nPlain.withLang == 1) && (nPlain.plain == 1) &&
         str::Contains(plain, StrL("<pre data-lang=\"js\"><code class=\"language-js\">")) &&
         str::Contains(plain, StrL("<pre><code>plain")) && !str::Contains(plain, StrL("pre class=\"mermaid\""));
    Str run = MermaidRunJs();
    ok = ok && str::Contains(run, StrL("pele.mount"));
    return ok;
}

bool MarkdownToc_UnitTestHighlightWikilinks() {
    struct {
        Str md;
        Str want;
    } cases[] = {
        {StrL("==hi==\n"), StrL("<p><mark>hi</mark></p>\n")},
        {StrL("==**bold**==\n"), StrL("<p><mark><strong>bold</strong></mark></p>\n")},
        {StrL("== highlighted ==\n"), StrL("<p><mark> highlighted </mark></p>\n")},
        {StrL("`==no==`\n"), StrL("<p><code>==no==</code></p>\n")},
        {StrL("[[Page]]\n"), StrL("<p><a href=\"Page.html\">Page</a></p>\n")},
        {StrL("[[folder/Page]]\n"), StrL("<p><a href=\"folder/Page.html\">Page</a></p>\n")},
        {StrL("[[Page.md]]\n"), StrL("<p><a href=\"Page.html\">Page</a></p>\n")},
        {StrL("[[./Page]]\n"), StrL("<p><a href=\"Page.html\">Page</a></p>\n")},
        {StrL("[[My Page]]\n"), StrL("<p><a href=\"My%20Page.html\">My Page</a></p>\n")},
        {StrL("[[Page#Hello World]]\n"), StrL("<p><a href=\"Page.html#hello-world\">Page</a></p>\n")},
        {StrL("[[#Hello World]]\n"), StrL("<p><a href=\"#hello-world\">Hello World</a></p>\n")},
        {StrL("[[Page|the alias]]\n"), StrL("<p><a href=\"Page.html\">the alias</a></p>\n")},
        {StrL("![[Page]]\n"), StrL("<p>![[Page]]</p>\n")},
        {StrL("[[../Page]]\n"), StrL("<p>[[../Page]]</p>\n")},
        {StrL("[[Photo.png]]\n"), StrL("<p>[[Photo.png]]</p>\n")},
        {StrL("==[[Page]]==\n"), StrL("<p><mark><a href=\"Page.html\">Page</a></mark></p>\n")},
    };
    for (auto& c : cases) {
        char* body = MarkdownToHtmlBody(c.md, CMARK_OPT_UNSAFE);
        if (!body) {
            return false;
        }
        bool ok = str::Eq(Str(body), c.want);
        if (!ok) {
            fprintf(stderr, "highlight/wikilink\n md: %s got: %s want: %s\n", c.md.s, body, c.want.s);
        }
        cmark_get_default_mem_allocator()->free(body);
        if (!ok) {
            return false;
        }
    }

    char* fenced = MarkdownToHtmlBody(StrL("```\n==no==\n[[Page]]\n```\n"), CMARK_OPT_UNSAFE);
    if (!fenced) {
        return false;
    }
    Str fence(fenced);
    bool fenceOk = str::Contains(fence, StrL("==no==")) && str::Contains(fence, StrL("[[Page]]")) &&
                   !str::Contains(fence, StrL("<mark>")) && !str::Contains(fence, StrL("href="));
    cmark_get_default_mem_allocator()->free(fenced);
    if (!fenceOk) {
        return false;
    }

    char* headed = MarkdownToHtmlBody(StrL("See [[#Hello World]]\n\n## Hello World\n"), CMARK_OPT_UNSAFE);
    if (!headed) {
        return false;
    }
    Str head(headed);
    bool headOk = str::Contains(head, StrL("href=\"#hello-world\"")) && str::Contains(head, StrL("id=\"hello-world\""));
    cmark_get_default_mem_allocator()->free(headed);
    return headOk;
}

bool MarkdownToc_TestLineBreaks() {
    Str markdown = StrL(
        "soft\nline\n\nhard  \nline\n\nslash\\\nline\n\n"
        "`inline\ncode`\n\n```text\ncode\nline\n```\n");
    Str tail = StrL(
        "<p>hard<br />\nline</p>\n<p>slash<br />\nline</p>\n"
        "<p><code>inline code</code></p>\n"
        "<pre><code class=\"language-text\">code\nline\n</code></pre>\n");
    struct {
        int options;
        Str firstParagraph;
    } cases[] = {{CMARK_OPT_DEFAULT, StrL("<p>soft\nline</p>\n")},
                 {CMARK_OPT_HARDBREAKS, StrL("<p>soft<br />\nline</p>\n")}};
    for (auto& c : cases) {
        char* body = MarkdownToHtmlBody(markdown, c.options);
        if (!body) {
            return false;
        }
        Str expected = str::JoinTemp(c.firstParagraph, tail);
        bool ok = str::Eq(Str(body), expected);
        cmark_get_default_mem_allocator()->free(body);
        if (!ok) {
            return false;
        }
    }
    return true;
}
