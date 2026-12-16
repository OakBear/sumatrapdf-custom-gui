/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/Dict.h"
#include "base/DirScan.h"
#include "base/File.h"
#include "base/GuessFileType.h"
#include "base/UITask.h"
#include "base/Win.h"
#include "gui/UIModels.h"
#include "gui/BrowserView.h"

#include "Settings.h"
#include "DisplayMode.h"
#include "DocController.h"
#include "DocProperties.h"
#include "EngineBase.h"
#include "AppSettings.h"

#include "base/JsonParser.h"
#include "SumatraPDF.h"
#include "WindowTab.h"
#include "MainWindow.h"
#include "MainWindowCommon.h"
#include "EmbeddedResources.h"
#include "MarkdownToc.h"
#include "FileThumbnails.h"
#include "PagePosition.h"
#include "MarkdownModel.h"

constexpr const char* kMdVirtualHost = "https://sumatrapdf.markdown/";
constexpr int kMdVirtualHostLen = sizeof("https://sumatrapdf.markdown/") - 1;

// The url without its ?query / #fragment. Unlike url::GetFullPathTemp() this
// does not percent-decode: a virtual url stays encoded end to end, so a file
// named "C#1.md" isn't read as page "C" plus fragment "1.html" (issue #6140).
static TempStr UrlPathTemp(Str url) {
    if (len(url) == 0) {
        return {};
    }
    TempStr path = str::DupTemp(url);
    str::TransCharsInPlace(path, StrL("#?"), StrL("\0\0"));
    path.len = len(path.s);
    return path;
}

static bool IsMarkdownVirtualHostUrl(Str url) {
    if (len(url) == 0) {
        return false;
    }
    if (str::StartsWith(url, Str(kMdVirtualHost))) {
        return true;
    }
    TempStr plain = UrlPathTemp(url);
    return plain && str::StartsWith(plain, Str(kMdVirtualHost));
}

// Virtual-host pages use an https:// scheme but are served in-app via WebView2.
static bool IsMarkdownExternalUrl(Str url) {
    if (len(url) == 0 || IsMarkdownVirtualHostUrl(url)) {
        return false;
    }
    return IsExternalUrl(url);
}

static TempStr NormalizeMarkdownUrlTemp(Str url) {
    TempStr plainUrl = UrlPathTemp(url);
    if (len(plainUrl) == 0) {
        return {};
    }
    if (str::StartsWith(plainUrl, Str(kMdVirtualHost))) {
        return plainUrl;
    }
    return str::JoinTemp(Str(kMdVirtualHost), plainUrl);
}

// Keep the #fragment: UrlPathTemp() strips it for page lookup and state
// tracking, but the browser needs it to scroll to a heading within the page.
static TempStr MarkdownBrowserNavigationUrl(Str url) {
    str::TrimPrefix(url, Str(kMdVirtualHost));
    return str::DupTemp(url);
}

// Extensions the embedded browser can display on its own: the pages we render
// plus the web resources WebView2 renders natively. An extension-less link is a
// link to another page (VirtualUrlToFileTemp() resolves the name to a .md file).
static bool IsBrowserViewableExt(Str urlOrPath) {
    static SeqStrings exts =
        ".md\0.markdown\0.html\0.htm\0.xhtml\0.txt\0.css\0.js\0.json\0"
        ".svg\0.png\0.apng\0.jpg\0.jpeg\0.gif\0.bmp\0.webp\0.avif\0.ico\0";
    TempStr ext = path::GetExtTemp(urlOrPath);
    return len(ext) == 0 || SeqStrIndexIS(exts, ext) >= 0;
}

// "...#page=3" -> "page=3", url-decoded
static TempStr UrlFragmentTemp(Str url) {
    Str frag = str::SliceFromChar(url, '#');
    if (len(frag) < 2) {
        return {};
    }
    return url::DecodeTemp(Str(frag.s + 1, frag.len - 1));
}

// A decoded url path must stay inside the document's folder. WebView2 collapses
// "../" in urls but not an encoded "%2e%2e%5c", which decodes to "..\".
static bool IsRelPathInDir(Str rel) {
    auto isSep = [](char c) { return c == '/' || c == '\\'; };
    if (path::IsAbsolute(rel) || (len(rel) > 0 && isSep(rel.s[0]))) {
        return false;
    }
    // reject any ".." segment: "a\..\..\b"
    int segStart = 0;
    for (int i = 0; i <= len(rel); i++) {
        if (i < len(rel) && !isSep(rel.s[i])) {
            continue;
        }
        if (str::Eq(Str(rel.s + segStart, i - segStart), StrL(".."))) {
            return false;
        }
        segStart = i + 1;
    }
    return true;
}

static TempStr RelPathFromBaseTemp(Str filePath, Str baseDir) {
    TempStr normFile = path::NormalizeTemp(filePath);
    TempStr normBase = path::NormalizeTemp(baseDir);
    if (len(normBase) == 0 || !str::TrimPrefix(normFile, normBase)) {
        return path::GetBaseNameTemp(filePath);
    }
    Str rel = normFile;
    str::TrimAny(rel, "/\\");
    if (len(rel) == 0) {
        return path::GetBaseNameTemp(filePath);
    }
    return str::DupTemp(rel);
}

static void DestroyOwnedTocTree(TocTree* tree);

// State shared with the background TOC builder. Outlives the model: it holds
// copies of everything the worker needs, and `model` is nulled (under the lock)
// when the model is destroyed, so a build that finishes too late is harmless.
struct MarkdownTocBuildTask {
    Mutex lock;
    MarkdownModel* model = nullptr;
    StrVec pages;
    Str baseDir;
    bool isHtml = false;
    bool singleDocMode = false;
    TocTree* tocTree = nullptr; // the result, owned until installed

    ~MarkdownTocBuildTask() {
        str::Free(baseDir);
        DestroyOwnedTocTree(tocTree);
    }
};

// Opens the document a link points at once we're out of the WebView2 callback.
// `model` is nulled when the model is destroyed, so
// a document closed before the task runs just drops the request.
struct MarkdownLaunchTask {
    MarkdownModel* model = nullptr;
    Str path; // owned
    Str dest; // owned
    bool openInNewWindow = false;
    bool revealOnly = false;
    Str findTerm; // owned
    bool matchCase = false;
    bool wholeWord = false;
    int findIdx = -1;
    int findGen = 0;

    ~MarkdownLaunchTask() {
        str::Free(path);
        str::Free(dest);
        str::Free(findTerm);
    }
};

static IPageDestination* NewMarkdownNamedDest(Arena* arena, Str url, int pageNo) {
    BrowserUrlType type = IsMarkdownExternalUrl(url) ? BrowserUrlType::External : BrowserUrlType::Internal;
    return NewBrowserDestination(arena, url, pageNo, type);
}

// ToC is built on a worker that can outlive the model, so it has its own arena
static void DestroyOwnedTocTree(TocTree* tree) {
    if (!tree) {
        return;
    }
    Arena* a = tree->arena;
    DestroyTocTree(tree);
    ArenaDelete(a);
}

class MarkdownHtmlWindowHandler : public BrowserViewCallback {
    MarkdownModel* mm;

  public:
    explicit MarkdownHtmlWindowHandler(MarkdownModel* mm) : mm(mm) {}
    ~MarkdownHtmlWindowHandler() override = default;

    bool OnBeforeNavigate(Str url, bool newWindow) override { return mm->OnBeforeNavigate(url, newWindow); }
    void OnDocumentComplete(Str url) override { mm->OnDocumentComplete(url); }
    void OnLButtonDown() override { mm->OnLButtonDown(); }
    Str GetDataForUrl(Str url) override { return mm->GetDataForUrl(url); }
    void DownloadData(Str url, Str data) override { mm->DownloadData(url, data); }
    void OnFindResult(int gen, int current, int total) override { mm->OnFindResult(gen, current, total); }
    void OnFindAllResult(Str payload) override { mm->OnFindAllResult(payload); }
    void OnJsNotify(Str method, Str paramsJson) override {
        if (str::Eq(method, StrL("mdState"))) {
            int vals[4] = {0, 0, 0, -1};
            json::Reader params(paramsJson);
            for (json::Value& v : params) {
                int idx = json::PathSegIndex(v.path);
                if (idx >= 0 && idx < 4 && v.path && !v.path->next) {
                    str::Parse(v.value, "%d", &vals[idx]);
                }
            }
            if (params.Ok()) {
                mm->OnReaderState(vals[0], vals[1], vals[2], vals[3]);
            }
            return;
        }
        if (str::Eq(method, StrL("mdOpenFile")) || str::Eq(method, StrL("mdSetPref"))) {
            TempStr a0{};
            TempStr a1{};
            json::Reader params(paramsJson);
            for (json::Value& v : params) {
                int idx = json::PathSegIndex(v.path);
                if (v.path && !v.path->next) {
                    if (idx == 0) a0 = v.value;
                    else if (idx == 1) a1 = v.value;
                }
            }
            if (!params.Ok() || len(a0) == 0) {
                return;
            }
            if (str::Eq(method, StrL("mdOpenFile"))) {
                mm->OnWorkspaceOpenFile(a0, a1);
            } else {
                mm->OnWorkspaceSetPref(a0, a1);
            }
        }
    }
};

MarkdownModel::MarkdownModel(DocControllerCallback* cb) : BrowserDocController(cb) {
    poolAlloc = ArenaNew();
}

MarkdownModel::~MarkdownModel() {
    if (tocBuildTask) {
        // a build may still be running; tell it there's nobody to deliver to
        ScopedMutex scope(&tocBuildTask->lock);
        tocBuildTask->model = nullptr;
        tocBuildTask = nullptr;
    }
    if (launchTask) {
        // a queued open has nobody to ask about the document anymore
        launchTask->model = nullptr;
        launchTask = nullptr;
    }
    CloseBrowser();
    DestroyOwnedTocTree(tocTree);
    ArenaDelete(poolAlloc);
    str::Free(fileName);
    str::Free(baseDir);
    str::Free(docTitle);
    str::Free(lastApiPayload);
}

Str MarkdownModel::GetFilePath() const {
    return fileName;
}

Str MarkdownModel::GetDefaultFileExt() const {
    return isHtml ? StrL(".html") : StrL(".md");
}

TempStr MarkdownModel::GetPropertyTemp(DocProp prop) {
    if (prop == DocProp::Title) {
        if (len(docTitle) > 0) {
            return str::DupTemp(docTitle);
        }
        return path::GetBaseNameTemp(fileName);
    }
    return {};
}

// the TOC is also built on a background thread, which has no model to ask, so
// this takes the two fields it needs instead of being a method
static TempStr FileToVirtualUrlTemp(Str filePath, Str baseDir, bool isHtml) {
    if (len(filePath) == 0) {
        return {};
    }
    TempStr rel = RelPathFromBaseTemp(filePath, baseDir);
    if (len(rel) == 0) {
        rel = path::GetBaseNameTemp(filePath);
    }
    rel = str::ReplaceTemp(rel, StrL("\\"), StrL("/"));
    // percent-encode the name: a space, '#', '%' or non-ASCII in it must not be
    // read back as url syntax (issue #6140). '.' stays literal, so the extension
    // below is still trimmed by length.
    rel = url::EncodePathTemp(rel);
    if (isHtml) {
        // .html files are served raw, so keep their real name/extension
        return fmt("%s%s", Str(kMdVirtualHost, kMdVirtualHostLen), rel);
    }
    Str relStr = rel;
    if (str::EndsWithI(relStr, StrL(".markdown"))) {
        relStr.len -= 9;
    } else if (str::EndsWithI(relStr, StrL(".md"))) {
        relStr.len -= 3;
    }
    return fmt("%s%s.html", Str(kMdVirtualHost, kMdVirtualHostLen), relStr);
}

TempStr MarkdownModel::FileToVirtualUrlTemp(Str filePath) const {
    return ::FileToVirtualUrlTemp(filePath, baseDir, isHtml);
}

// Resolve relative "_up/<k>/<rest>" safely from anchorDir without escaping
// drive/UNC roots.
static TempStr ResolveUpRelPathTemp(Str anchorDir, Str rel) {
    TempStr norm = str::ReplaceTemp(rel, StrL("\\"), StrL("/"));
    if (!str::StartsWith(norm, StrL("_up/"))) {
        return {};
    }
    Str afterPrefix(norm.s + 4, len(norm) - 4);
    Str countStr, rest;
    if (!str::CutChar(afterPrefix, '/', &countStr, &rest) || len(rest) == 0) {
        return {};
    }
    int ups = 0;
    for (int i = 0; i < len(countStr); i++) {
        if (countStr.s[i] < '0' || countStr.s[i] > '9') {
            return {};
        }
        ups = ups * 10 + (countStr.s[i] - '0');
    }
    if (ups < 1 || ups > 8) {
        return {};
    }
    TempStr restOs = str::ReplaceTemp(rest, StrL("/"), StrL(kPathSep));
    if (!IsRelPathInDir(restOs)) {
        return {};
    }
    TempStr dir = path::NormalizeTemp(anchorDir);
    for (int i = 0; i < ups; i++) {
        TempStr parent = path::GetDirTemp(dir);
        if (len(parent) == 0 || path::IsSame(parent, dir)) {
            return {};
        }
        dir = parent;
    }
    return path::JoinTemp(dir, restOs);
}

TempStr MarkdownModel::VirtualUrlToFileTemp(Str url) const {
    if (len(url) == 0 || !str::TrimPrefix(url, Str(kMdVirtualHost))) {
        return {};
    }
    Str pathPart = url;
    Str fragment = str::SliceFromChar(pathPart, '#');
    if (fragment) {
        pathPart = Str(pathPart.s, (int)(fragment.s - pathPart.s));
    }
    Str query = str::SliceFromChar(pathPart, '?');
    if (query) {
        pathPart = Str(pathPart.s, (int)(query.s - pathPart.s));
    }

    TempStr fullPlain = str::JoinTemp(Str(kMdVirtualHost), pathPart);
    int histIdx = navHistoryUrls.Find(fullPlain);
    if (histIdx >= 0 && histIdx < len(navHistoryFiles)) {
        return str::DupTemp(navHistoryFiles[histIdx]);
    }

    // url path -> file path: decode first, a '/' or '\' can't be in a file name
    TempStr decoded = url::DecodeTemp(pathPart);
    TempStr anchorDir = len(fileName) > 0 ? path::GetDirTemp(fileName) : str::DupTemp(baseDir);
    TempStr upResolved = ResolveUpRelPathTemp(anchorDir, decoded);
    if (upResolved) {
        if (isHtml) {
            return upResolved;
        }
        if (str::EndsWithI(upResolved, StrL(".html"))) {
            Str stem(upResolved.s, len(upResolved) - 5);
            TempStr mdPath = str::JoinTemp(stem, StrL(".md"));
            if (file::Exists(mdPath)) {
                return mdPath;
            }
            TempStr mdownPath = str::JoinTemp(stem, StrL(".markdown"));
            if (file::Exists(mdownPath)) {
                return mdownPath;
            }
            return mdPath;
        }
        return upResolved;
    }

    TempStr rel = str::ReplaceTemp(decoded, StrL("/"), StrL(kPathSep));
    if (!IsRelPathInDir(rel)) {
        return {};
    }
    if (isHtml) {
        // page urls keep their real name; images/links resolve against baseDir too
        return path::JoinTemp(baseDir, rel);
    }
    if (str::EndsWithI(rel, StrL(".html"))) {
        // a page url made by FileToVirtualUrlTemp(): <name>.html for <name>.md
        rel.len -= 5;
    } else {
        // a file referenced by its real name: an image, a raw link to
        // another .md file etc.
        TempStr direct = path::JoinTemp(baseDir, rel);
        if (pages.Find(direct) >= 0 || file::Exists(direct)) {
            return direct;
        }
        // fall through: possibly an extension-less link to a page
    }
    TempStr mdPath = path::JoinTemp(baseDir, Str(str::JoinTemp(rel, StrL(".md"))));
    if (pages.Find(mdPath) >= 0 || file::Exists(mdPath)) {
        return mdPath;
    }
    TempStr mdownPath = path::JoinTemp(baseDir, Str(str::JoinTemp(rel, StrL(".markdown"))));
    if (pages.Find(mdownPath) >= 0 || file::Exists(mdownPath)) {
        return mdownPath;
    }
    return mdPath;
}

void MarkdownModel::FindAllPages(Str term, bool matchCase, bool wholeWord, int gen) {
    if (!docView) {
        return;
    }
    StrVec urls;
    for (Str page : pages) {
        urls.Append(FileToVirtualUrlTemp(page));
    }
    BrowserViewFindAllPages(docView, urls, term, matchCase, wholeWord, gen);
}

// A cross-file link needs its own tab. Same-file links stay in the reader.
TempStr MarkdownModel::LinkedDocPathTemp(Str url) const {
    if (len(url) == 0 || str::StartsWith(url, StrL("#")) || IsMarkdownExternalUrl(url)) {
        return {};
    }
    // WebView2 reports an in-document url with the virtual host already stripped
    // ("sub/doc.pdf"), a TOC destination carries it; normalize to have it
    TempStr virtualUrl = NormalizeMarkdownUrlTemp(url);
    Str urlPath = virtualUrl;
    if (!str::TrimPrefix(urlPath, Str(kMdVirtualHost)) || len(urlPath) == 0) {
        return {};
    }
    bool browserViewable = IsBrowserViewableExt(urlPath);
    if (isHtml && browserViewable) {
        return {};
    }
    if (browserViewable) {
        if (str::Eq(virtualUrl, FileToVirtualUrlTemp(fileName))) {
            return {};
        }
        TempStr page = VirtualUrlToFileTemp(virtualUrl);
        if (file::Exists(page)) {
            return path::IsSame(page, fileName) ? Str{} : path::NormalizeTemp(page);
        }
    }
    TempStr decoded = url::DecodeTemp(urlPath);
    TempStr anchorDir = len(fileName) > 0 ? path::GetDirTemp(fileName) : str::DupTemp(baseDir);
    TempStr upResolved = ResolveUpRelPathTemp(anchorDir, decoded);
    TempStr rel = str::ReplaceTemp(decoded, StrL("/"), StrL(kPathSep));
    if (len(upResolved) == 0 && !IsRelPathInDir(rel)) {
        return {};
    }
    TempStr target = path::NormalizeTemp(upResolved ? upResolved : path::JoinTemp(baseDir, rel));
    return path::IsSame(target, fileName) ? Str{} : target;
}

// Runs on the UI thread, from the message loop.
static void MarkdownLaunchDoc(MarkdownLaunchTask* task) {
    AutoDelete<MarkdownLaunchTask> delTask(task);
    MarkdownModel* mm = task->model;
    if (!mm) {
        return;
    }
    mm->launchTask = nullptr;
    if (task->revealOnly) {
        if (len(task->path) > 0) {
            OpenPathInDefaultFileManager(task->path);
        }
        return;
    }
    if (!mm->cb) {
        return;
    }
    // a fragment is the destination to scroll to in the opened document, the
    // same way LinkHandler::LaunchURL() treats one on a file:// url
    auto* dest = new PageDestinationFile(task->path, task->dest);
    dest->openInNewWindow = task->openInNewWindow;
    mm->cb->GotoLink(dest);
    delete dest;
    if (task->findTerm) {
        WindowTab* tab = FindTabByFile(task->path);
        MarkdownModel* target = tab ? tab->AsMarkdown() : nullptr;
        if (target) {
            target->GoToPageWithFind(target->CurrentPageNo(), task->findTerm, task->matchCase, task->wholeWord,
                                     task->findIdx, task->findGen);
        }
    }
}

void MarkdownModel::QueueDocumentOpen(Str path, Str dest, bool newWindow, bool revealOnly) {
    if (len(path) == 0 || launchTask) {
        return;
    }
    auto* task = new MarkdownLaunchTask;
    task->model = this;
    task->path = str::Dup(path);
    task->dest = str::Dup(dest);
    task->openInNewWindow = newWindow;
    task->revealOnly = revealOnly;
    launchTask = task;
    auto fn = MkFunc0(MarkdownLaunchDoc, task);
    uitask::Post(fn, "MarkdownLaunchDoc");
}

void MarkdownModel::OnWorkspaceOpenFile(Str path, Str mode) {
    QueueDocumentOpen(path, {}, str::EqI(mode, StrL("window")), str::EqI(mode, StrL("reveal")));
}

struct MarkdownPrefTask {
    Str key;
    Str val;
    ~MarkdownPrefTask() {
        str::Free(key);
        str::Free(val);
    }
};

static void ApplyReaderTheme(MarkdownModel* model) {
    BrowserViewEval(model->docView, fmt("window.__sumatraSetMarkdownTheme?.('%s')", MarkdownReaderTheme()));
}

void SetMarkdownReaderTheme(Str theme) {
    if (!gSettings || str::Eq(theme, MarkdownReaderTheme())) {
        return;
    }
    if (!str::Eq(theme, StrL("auto")) && !str::Eq(theme, StrL("light")) &&
        !str::Eq(theme, StrL("dark")) && !str::Eq(theme, StrL("sepia"))) {
        return;
    }
    str::ReplaceWithCopy(&gSettings->markdownUI.theme, theme);
    ScheduleSaveSettings();
    for (MainWindow* win : gWindows) {
        for (WindowTab* tab : win->Tabs()) {
            MarkdownModel* mm = tab->AsMarkdown();
            if (mm && !mm->isHtml && mm->docView) {
                ApplyReaderTheme(mm);
            }
        }
    }
}

static void MarkdownApplyPrefTask(MarkdownPrefTask* task) {
    AutoDelete<MarkdownPrefTask> del(task);
    if (!gSettings) {
        return;
    }
    if (str::Eq(task->key, StrL("theme"))) {
        SetMarkdownReaderTheme(task->val);
        return;
    }
    if (str::Eq(task->key, StrL("maxWidth"))) {
        int width = 0;
        if (str::Parse(task->val, "%d", &width) && width >= 0 && width != gSettings->markdownUI.maxWidth) {
            gSettings->markdownUI.maxWidth = width;
            ScheduleSaveSettings();
        }
        return;
    }
    if (str::Eq(task->key, StrL("preserveLineBreaks"))) {
        bool preserve = str::Eq(task->val, StrL("1")) || str::EqI(task->val, StrL("true"));
        if (gSettings->markdownUI.preserveLineBreaks == preserve) {
            return;
        }
        gSettings->markdownUI.preserveLineBreaks = preserve;
        ScheduleSaveSettings();
        for (MainWindow* win : gWindows) {
            for (WindowTab* tab : win->Tabs()) {
                MarkdownModel* mm = tab->AsMarkdown();
                if (mm && !mm->isHtml) {
                    mm->ReloadContent(false);
                }
            }
        }
    }
}

void MarkdownModel::OnWorkspaceSetPref(Str key, Str val) {
    auto* t = new MarkdownPrefTask{str::Dup(key), str::Dup(val)};
    uitask::Post(MkFunc0(MarkdownApplyPrefTask, t), "MarkdownWorkspaceSetPref");
}

// Defer tab switches until WebView2 has finished dispatching the link event.
bool MarkdownModel::OpenLinkedDocument(Str url) {
    if (!cb) {
        return false;
    }
    TempStr filePath = LinkedDocPathTemp(url);
    if (len(filePath) == 0) {
        return false;
    }
    Str dest = UrlFragmentTemp(url);
    if (dest && GuessFileTypeFromName(filePath, true) == FileType::Markdown) {
        dest = str::JoinTemp(StrL("#"), url::EncodePathTemp(dest));
    }
    QueueDocumentOpen(filePath, dest);
    return true;
}

bool MarkdownModel::DisplayPage(Str pageUrl) {
    if (len(pageUrl) == 0) {
        return false;
    }
    pageUrl = str::DupTemp(pageUrl);
    if (IsMarkdownExternalUrl(pageUrl)) {
        if (cb) {
            auto* item = NewBrowserTocItem(nullptr, {}, 1, pageUrl, BrowserUrlType::External);
            cb->GotoLink(item->dest);
            FreeTocItemRec(nullptr, item);
        }
        return false;
    }

    TempStr plainUrl = UrlPathTemp(pageUrl);
    int pageNo = pages.Find(VirtualUrlToFileTemp(plainUrl)) + 1;
    if (pageNo < 1) {
        pageNo = currentPageNo;
    }

    skipNextBeforeNavigateScrollSave = true;
    str::ReplaceWithCopy(&currentPageUrl, plainUrl);
    currentPageNo = pageNo;
    if (docView) {
        Str navUrl = MarkdownBrowserNavigationUrl(pageUrl);
        BrowserViewNavigate(docView, navUrl);
    }
    return true;
}

void MarkdownModel::GoToPage(int pageNo, bool /*addNavPoint*/) {
    if (!ValidPageNo(pageNo)) {
        return;
    }
    if (pageNo == currentPageNo && len(currentPageUrl) > 0) {
        DisplayPage(currentPageUrl);
        return;
    }
    Str target = pages[pageNo - 1];
    if (!isHtml && !path::IsSame(target, fileName)) {
        QueueDocumentOpen(target);
        // Folder-wide search also navigates via GoToPage. Highlight the hit
        // in the destination tab once its document is ready.
        if (hasPendingFind) {
            if (launchTask && path::IsSame(launchTask->path, target)) {
                str::ReplaceWithCopy(&launchTask->findTerm, pendingFindTerm);
                launchTask->matchCase = pendingFindMatchCase;
                launchTask->wholeWord = pendingFindWholeWord;
                launchTask->findIdx = pendingFindIdx;
                launchTask->findGen = pendingFindGen;
            }
            hasPendingFind = false;
            str::FreePtr(&pendingFindTerm);
        }
        return;
    }
    DisplayPage(FileToVirtualUrlTemp(target));
}

MarkdownModel* MarkdownModel::AsMarkdown() {
    return this;
}

BrowserViewCallback* MarkdownModel::CreateBrowserCallback() {
    return new MarkdownHtmlWindowHandler(this);
}

Str MarkdownModel::BrowserVirtualHost() const {
    return Str(kMdVirtualHost);
}

TempStr MarkdownModel::NormalizeScrollUrlTemp(Str url) const {
    return UrlPathTemp(url);
}

TempStr MarkdownModel::ScrollUrlForPageTemp(int pageNo) const {
    return FileToVirtualUrlTemp(pages[pageNo - 1]);
}

bool MarkdownModel::OnBeforeNavigate(Str url, bool newWindow) {
    if (skipNextBeforeNavigateScrollSave) {
        skipNextBeforeNavigateScrollSave = false;
    } else {
        SaveHtmlScrollPos();
    }
    if (cb) {
        cb->FocusFrame(false);
    }
    // external links go to the OS browser / link handler — never navigate the
    // document webview off-document (issue #5920)
    if (IsMarkdownExternalUrl(url)) {
        if (url && cb) {
            auto* item = NewBrowserTocItem(nullptr, {}, 1, url, BrowserUrlType::External);
            cb->GotoLink(item->dest);
            FreeTocItemRec(nullptr, item);
        }
        return false;
    }
    if (OpenLinkedDocument(url)) {
        return false;
    }
    // new-window request for an in-document URL: navigate in place
    if (newWindow) {
        if (url) {
            DisplayPage(url);
        }
        return false;
    }
    return true;
}

// a capture outlives its model when the tab closes first, so it only keeps the path
struct HtmlThumbnailCapture {
    Str filePath;
};

static void HtmlThumbnailCaptured(HtmlThumbnailCapture* d, Str png) {
    SetThumbnailFromImage(d->filePath, png);
    str::Free(d->filePath);
    delete d;
}

// the thumbnail is a picture of the loaded page, taken once, before the saved scroll position is restored
void MarkdownModel::MaybeCaptureThumbnail(Str filePath) {
    if (!isHtml || didCaptureThumbnail || !path::IsSame(filePath, pages[0])) {
        return;
    }
    didCaptureThumbnail = true;
    auto* d = new HtmlThumbnailCapture{str::Dup(filePath)};
    if (!BrowserViewCapturePng(docView, MkFunc1(HtmlThumbnailCaptured, d))) {
        str::Free(d->filePath);
        delete d;
    }
}

void MarkdownModel::OnDocumentComplete(Str url) {
    if (len(url) == 0) {
        return;
    }
    TempStr plainUrl = NormalizeMarkdownUrlTemp(url);
    TempStr filePath = VirtualUrlToFileTemp(plainUrl);
    MaybeCaptureThumbnail(filePath);
    int pageNo = pages.Find(filePath) + 1;
    if (pageNo < 1) {
        pageNo = currentPageNo;
    }
    currentPageNo = pageNo;
    str::ReplaceWithCopy(&currentPageUrl, plainUrl);
    // Keep GetFilePath() on the currently shown .md (folder multi-file model).
    if (ValidPageNo(pageNo)) {
        str::ReplaceWithCopy(&this->fileName, pages[pageNo - 1]);
    }

    // a heading fragment is the destination; don't overwrite it with a
    // previously saved scroll (often 0 from the initial page load)
    if (UrlFragmentTemp(url)) {
        restoreHtmlScrollPos = false;
    } else if (GetSavedHtmlScrollPosForUrl(plainUrl, &htmlScrollPos)) {
        restoreHtmlScrollPos = true;
    }
    FinishDocumentLoad(pageNo);
    if (!isHtml && docView) {
        ApplyReaderTheme(this);
    }
}

static bool IsPageScriptUrl(Str url, Str name) {
    return str::EqI(url, name) || (str::EndsWithI(url, name) && url.s[len(url) - len(name) - 1] == '/');
}

// Scripts and offline libraries served from https://sumatrapdf.markdown/
static Str PageScriptData(Str url) {
    Str pathOnly = url;
    str::TrimPrefix(pathOnly, Str(kMdVirtualHost));
    if (str::StartsWithI(pathOnly, StrL("_md_assets/"))) {
        int n = 0;
        u8* asset = GetEmbeddedFileData(pathOnly, &n);
        Str res = (asset && n > 0) ? str::Dup(Str((const char*)asset, n)) : Str{};
        free(asset);
        return res;
    }
    Str embedded[] = {StrL("pele.min.js"), StrL("microlighter.min.js")};
    for (Str name : embedded) {
        if (!IsPageScriptUrl(url, name)) {
            continue;
        }
        int n = 0;
        u8* js = GetEmbeddedFileData(name, &n);
        Str res = (js && n > 0) ? str::Dup(Str((const char*)js, n)) : Str{};
        free(js);
        return res;
    }
    if (IsPageScriptUrl(url, StrL("mermaid-run.js"))) {
        return str::Dup(MermaidRunJs());
    }
    if (IsPageScriptUrl(url, StrL("md-reader.js")) || IsPageScriptUrl(url, StrL("code-run.js"))) {
        return str::Dup(MdReaderRunJs());
    }
    return {};
}

static void AppendJsonEscaped(str::Builder& out, Str s) {
    out.AppendChar('"');
    for (int i = 0; i < len(s); i++) {
        unsigned char c = (unsigned char)s.s[i];
        if (c == '"') {
            out.Append(StrL("\\\""));
        } else if (c == '\\') {
            out.Append(StrL("\\\\"));
        } else if (c == '\b') {
            out.Append(StrL("\\b"));
        } else if (c == '\f') {
            out.Append(StrL("\\f"));
        } else if (c == '\n') {
            out.Append(StrL("\\n"));
        } else if (c == '\r') {
            out.Append(StrL("\\r"));
        } else if (c == '\t') {
            out.Append(StrL("\\t"));
        } else if (c < 0x20) {
            out.Append(fmt("\\u%04x", (unsigned)c));
        } else {
            out.AppendChar((char)c);
        }
    }
    out.AppendChar('"');
}

struct MdDirItem {
    Str name;
    Str path;
    Str ext;
    bool isDir = false;
    bool isMd = false;
    bool isCurrent = false;
};

static TempStr WorkspaceParentDirTemp(Str dir) {
    // At a UNC share root, going up would enumerate the server as a file directory.
    Str rootCheck = dir;
    if (str::TrimPrefix(rootCheck, StrL("\\\\?\\UNC\\"))) {
        rootCheck = str::JoinTemp(StrL("\\\\"), rootCheck);
    } else {
        str::TrimPrefix(rootCheck, StrL("\\\\?\\"));
    }
    if (PathIsRootW(CWStrTemp(rootCheck))) {
        return {};
    }
    TempStr parent = path::GetDirTemp(dir);
    if (str::StartsWith(parent, StrL("\\\\?\\")) && len(parent) == 6 && str::EndsWith(parent, StrL(":"))) {
        return str::JoinTemp(parent, StrL("\\"));
    }
    return parent;
}

static TempStr WorkspaceAbsolutePathTemp(Str input, Str base) {
    TempStr path = str::ReplaceTemp(input, StrL("/"), StrL("\\"));
    if (len(path) == 2 && path.s[1] == ':') {
        path = str::JoinTemp(path, StrL("\\"));
    } else if (str::StartsWith(path, StrL("\\")) && !str::StartsWith(path, StrL("\\\\"))) {
        Str root = base;
        for (TempStr parent = WorkspaceParentDirTemp(root); parent; parent = WorkspaceParentDirTemp(root)) {
            if (str::Eq(parent, root)) {
                break;
            }
            root = parent;
        }
        path = path::JoinTemp(root, Str(path.s + 1, path.len - 1));
    } else if (!path::IsAbsolute(path)) {
        path = path::JoinTemp(base, path);
    }
    return path::NormalizeTemp(path);
}

static TempStr ResolveWorkspacePathTemp(Str input, Str base) {
    str::TrimWs(input);
    const Str quotes[][2] = {{StrL("\""), StrL("\"")}, {StrL("'"), StrL("'")},
                             {StrL("“"), StrL("”")}, {StrL("‘"), StrL("’")}, {StrL("<"), StrL(">")}};
    for (const auto& pair : quotes) {
        if (len(input) >= len(pair[0]) + len(pair[1]) && str::StartsWith(input, pair[0]) &&
            str::EndsWith(input, pair[1])) {
            input.s += len(pair[0]);
            input.len -= len(pair[0]) + len(pair[1]);
            break;
        }
    }
    if (len(input) == 0 || len(input) != len(CStrTemp(input))) {
        return {};
    }

    if (str::StartsWithI(input, StrL("file:"))) {
        Str authority = input;
        bool hasAuthority = str::TrimPrefixI(authority, StrL("file://"));
        if (hasAuthority && str::TrimPrefixI(authority, StrL("localhost/"))) {
            input = str::JoinTemp(StrL("file:///"), authority);
            hasAuthority = false;
        }
        TempStr path;
        PathFromFileUriTemp(input, &path, nullptr);
        if (len(path) == 0 || len(path) != len(CStrTemp(path))) {
            return {};
        }
        if (hasAuthority && !str::StartsWith(authority, StrL("/")) && !(path.len >= 2 && path.s[1] == ':')) {
            path = str::JoinTemp(StrL("\\\\"), path);
        }
        return WorkspaceAbsolutePathTemp(path, base);
    }

    Str expandedInput = input;
    if (str::Eq(input, StrL("~")) || str::StartsWith(input, StrL("~/")) || str::StartsWith(input, StrL("~\\"))) {
        Str rest(input.s + 1, input.len - 1);
        expandedInput = str::JoinTemp(StrL("%USERPROFILE%"), rest);
    }
    if (str::ContainsChar(expandedInput, '%')) {
        // Expand or interpret the prefix before normalizing away any '..'.
        const WCHAR* pattern = CWStrTemp(expandedInput);
        DWORD capacity = ExpandEnvironmentStringsW(pattern, nullptr, 0);
        if (capacity > 0 && capacity <= 32768) {
            WCHAR* expanded = AllocArrayTemp<WCHAR>((int)capacity);
            DWORD count = ExpandEnvironmentStringsW(pattern, expanded, capacity);
            if (count > 0 && count <= capacity) {
                TempStr expansion = ToUtf8Temp(WStr(expanded, (int)count - 1));
                if (!str::Eq(expansion, expandedInput)) {
                    TempStr candidate = WorkspaceAbsolutePathTemp(expansion, base);
                    if (path::GetType(candidate) != path::Type::None) {
                        return candidate;
                    }
                }
            }
        }
    }

    // Preserve an exact filename containing a sequence like '%20'.
    TempStr literal = WorkspaceAbsolutePathTemp(input, base);
    if (str::ContainsChar(input, '%') && path::GetType(literal) == path::Type::None) {
        TempStr decoded = url::DecodeTemp(input);
        if (len(decoded) == len(CStrTemp(decoded))) {
            return WorkspaceAbsolutePathTemp(decoded, base);
        }
    }
    return literal;
}

static Str BuildWorkspaceApiJson(Str url, Str fileName, Str baseDir, Str* apiBufOut) {
    constexpr Str listPrefix = StrL("https://sumatrapdf.markdown/_md_api/list/");
    constexpr Str pathPrefix = StrL("https://sumatrapdf.markdown/_md_api/path/");
    constexpr Str listSuffix = StrL(".json");
    bool resolveInput = str::TrimPrefix(url, pathPrefix);
    if ((!resolveInput && !str::TrimPrefix(url, listPrefix)) || !str::EndsWith(url, listSuffix)) {
        return {};
    }
    // WebView strips the query string before calling the resource provider.
    // Keep the encoded directory in the resource path and decode it exactly once.
    url.len -= listSuffix.len;
    TempStr curFile = len(fileName) > 0 ? path::NormalizeTemp(fileName) : Str{};
    TempStr curDir = curFile ? path::GetDirTemp(curFile) : path::NormalizeTemp(baseDir);
    TempStr targetDir = curDir;
    if (resolveInput) {
        Str encodedBase, encodedInput;
        if (!str::CutChar(url, '/', &encodedBase, &encodedInput)) {
            return {};
        }
        TempStr base = url::DecodeTemp(encodedBase);
        targetDir = ResolveWorkspacePathTemp(url::DecodeTemp(encodedInput), base && path::IsAbsolute(base) ? base : curDir);
        if (targetDir && path::GetType(targetDir) == path::Type::File) {
            str::Builder out;
            out.Append(StrL("{\"openFile\":"));
            AppendJsonEscaped(out, targetDir);
            out.AppendChar('}');
            str::Free(*apiBufOut);
            *apiBufOut = out.TakeStr();
            return *apiBufOut;
        }
    } else if (url) {
        TempStr reqDir = url::DecodeTemp(url);
        if (!path::IsAbsolute(reqDir)) {
            return {};
        }
        targetDir = path::NormalizeTemp(reqDir);
    }
    while (len(targetDir) > 3 && str::EndsWith(targetDir, StrL("\\")) && targetDir.s[targetDir.len - 2] != ':') {
        targetDir.len--;
    }
    if (len(targetDir) == 0 || !dir::Exists(targetDir)) {
        return {};
    }

    DirIter di{targetDir};
    di.includeDirs = true;
    di.includeFiles = true;
    di.recurse = false;
    TempStr currentName = str::EqI(curDir, targetDir) ? path::GetBaseNameTemp(curFile) : Str{};
    Vec<MdDirItem> items;
    for (DirIterEntry* de : di) {
        if (!de || len(de->name) == 0) {
            continue;
        }
        if (str::EqI(de->name, StrL("desktop.ini")) || str::EqI(de->name, StrL("thumbs.db"))) {
            continue;
        }
        MdDirItem item;
        item.name = str::Dup(de->name);
        item.path = str::Dup(de->filePath);
        item.isDir = de->isDir;
        if (!de->isDir) {
            Str ext = path::GetExtTemp(de->name);
            str::TrimPrefix(ext, StrL("."));
            item.ext = str::Dup(ext);
            item.isMd = str::EqI(ext, StrL("md")) || str::EqI(ext, StrL("markdown"));
            item.isCurrent = str::EqI(de->name, currentName);
        }
        VecAppend(items, item);
    }

    str::Builder out;
    std::sort(items.begin(), items.end(), [](const MdDirItem& a, const MdDirItem& b) {
        if (a.isDir != b.isDir) {
            return a.isDir;
        }
        return str::CmpNatural(a.name, b.name) < 0;
    });

    out.Append(StrL("{\"file\":"));
    AppendJsonEscaped(out, curFile);
    out.Append(StrL(",\"fileDir\":"));
    AppendJsonEscaped(out, curDir);
    out.Append(StrL(",\"dir\":"));
    AppendJsonEscaped(out, targetDir);
    out.Append(StrL(",\"parent\":"));
    AppendJsonEscaped(out, WorkspaceParentDirTemp(targetDir));
    out.Append(StrL(",\"entries\":["));
    for (int i = 0; i < len(items); i++) {
        const MdDirItem& it = items[i];
        if (i > 0) out.AppendChar(',');
        out.Append(StrL("{\"name\":"));
        AppendJsonEscaped(out, it.name);
        out.Append(StrL(",\"path\":"));
        AppendJsonEscaped(out, it.path);
        out.Append(StrL(",\"ext\":"));
        AppendJsonEscaped(out, it.ext);
        out.Append(fmt(",\"isDir\":%s,\"isMd\":%s,\"isCurrent\":%s}", it.isDir ? StrL("true") : StrL("false"),
                       it.isMd ? StrL("true") : StrL("false"), it.isCurrent ? StrL("true") : StrL("false")));
        str::Free(it.name);
        str::Free(it.path);
        str::Free(it.ext);
    }
    out.Append(StrL("]}"));
    str::Free(*apiBufOut);
    *apiBufOut = out.TakeStr();
    return *apiBufOut;
}

Str MarkdownModel::GetDataForUrl(Str url) {
    ScopedMutex scope(&docAccess);
    TempStr plainUrl = NormalizeMarkdownUrlTemp(url);
    if (str::StartsWithI(plainUrl, StrL("https://sumatrapdf.markdown/_md_api/"))) {
        return isHtml || gPluginMode || !CanAccessDisk()
                   ? Str{}
                   : BuildWorkspaceApiJson(plainUrl, fileName, baseDir, &lastApiPayload);
    }
    Str cached = GetCachedData(plainUrl);
    if (cached) {
        return cached;
    }

    Str data = PageScriptData(plainUrl);
    if (len(data) == 0) {
        TempStr filePath = VirtualUrlToFileTemp(plainUrl);
        if (len(filePath) > 0 && navHistoryUrls.Find(plainUrl) < 0) {
            navHistoryUrls.Append(plainUrl);
            navHistoryFiles.Append(filePath);
        }
        // in html mode every resource (the page, images, linked pages) is served raw;
        // in markdown mode .md/.markdown/.html are rendered to a styled page and other
        // resources (images) are served raw
        bool renderMd = !isHtml && filePath &&
                        (str::EndsWithI(filePath, StrL(".md")) || str::EndsWithI(filePath, StrL(".markdown")) ||
                         str::EndsWithI(filePath, StrL(".html")));
        if (renderMd) {
            Str md = file::ReadFile(filePath);
            if (md) {
                TempStr fmTitle = MarkdownExtractTitleTemp(md);
                str::ReplaceWithCopy(&docTitle, fmTitle);
                data = MarkdownToHtmlPage(md);
            }
            str::Free(md);
        } else if (filePath) {
            data = file::ReadFile(filePath);
        }
    }

    if (len(data) == 0) {
        str::Free(data);
        return {};
    }
    return CacheData(plainUrl, data);
}

// engine-owned; do not delete
IPageDestination* MarkdownModel::GetNamedDest(Str name) {
    if (!isHtml && str::StartsWith(name, StrL("#"))) {
        TempStr url = str::JoinTemp(FileToVirtualUrlTemp(fileName), name);
        return NewMarkdownNamedDest(poolAlloc, url, currentPageNo);
    }
    TempStr url = UrlPathTemp(name);
    int pageNo = 0;
    TempStr filePath = VirtualUrlToFileTemp(url);
    if (filePath) {
        pageNo = pages.Find(filePath) + 1;
    }
    pageNo = std::max(pageNo, 1);
    return NewMarkdownNamedDest(poolAlloc, url, pageNo);
}

TocTree* MarkdownModel::GetToc() {
    return tocTree;
}

void MarkdownModel::CreateThumbnail(Size /*size*/, const OnBitmapRendered* /*saveThumbnail*/) {}

bool MarkdownModel::IsSupportedFileType(FileType kind) {
    return kind == FileType::Markdown || kind == FileType::HTML;
}

bool MarkdownModel::IsHtmlFileType(FileType kind) {
    return kind == FileType::HTML;
}

bool MarkdownModel_UnitTestBrowserNavigationUrl() {
    Str url = StrL("https://sumatrapdf.markdown/issue-5842.html#target-heading");
    if (!str::Eq(MarkdownBrowserNavigationUrl(url), StrL("issue-5842.html#target-heading"))) {
        return false;
    }
    Str spacedFrag = StrL("https://sumatrapdf.markdown/dir/Test%20Test.html#heading");
    if (!str::Eq(MarkdownBrowserNavigationUrl(spacedFrag), StrL("dir/Test%20Test.html#heading"))) {
        return false;
    }
    // the name's own '#' is already %23, so only the real fragment is one
    Str hashName = StrL("https://sumatrapdf.markdown/C%231.html#heading");
    return str::Eq(UrlPathTemp(hashName), StrL("https://sumatrapdf.markdown/C%231.html"));
}

// trace items own their strings: the full TOC is built on a background thread,
// which must not touch the model's arena (the model can go away under it)
static void FreeTocTrace(Vec<BrowserTocTraceItem>& tocTrace) {
    for (BrowserTocTraceItem& ti : tocTrace) {
        str::Free(ti.title);
        str::Free(ti.url);
    }
    VecReset(tocTrace);
}

static void AppendFileTocTraceItem(Vec<BrowserTocTraceItem>& tocTrace, Str filePath, Str pageUrl, int pageNo) {
    BrowserTocTraceItem fileItem;
    // first-level items show the full file name, extension included
    fileItem.title = str::Dup(path::GetBaseNameTemp(filePath));
    fileItem.url = str::Dup(pageUrl);
    fileItem.level = 1;
    fileItem.pageNo = pageNo;
    VecAppend(tocTrace, fileItem);
}

// The TOC we can build without reading a single file. Parsing every sibling
// .html file to find its headings takes minutes in a directory with thousands
// of them (#5918), so the document opens with this and BuildFullToc() replaces
// it when it's ready.
static TocTree* BuildFilesOnlyToc(Arena* arena, StrVec& pages, Str baseDir, bool isHtml) {
    Vec<BrowserTocTraceItem> tocTrace;
    for (int i = 0; i < len(pages); i++) {
        Str filePath = pages[i];
        AppendFileTocTraceItem(tocTrace, filePath, FileToVirtualUrlTemp(filePath, baseDir, isHtml), i + 1);
    }
    TocTree* res = BuildBrowserTocTree(arena, tocTrace);
    FreeTocTrace(tocTrace);
    return res;
}

// the real TOC: every file plus the hierarchy of headings inside it (or flat
// heading outline in standalone single-document mode)
static TocTree* BuildFullToc(Arena* arena, StrVec& pages, Str baseDir, bool isHtml, bool singleDocMode) {
    Vec<MarkdownFileToc> fileTocs;
    ParseMarkdownTocsParallel(pages, isHtml, fileTocs);

    Vec<BrowserTocTraceItem> tocTrace;
    bool flattenRoot = singleDocMode && !isHtml && len(fileTocs) == 1;
    for (int i = 0; i < len(fileTocs); i++) {
        MarkdownFileToc& ft = fileTocs[i];
        int pageNo = i + 1;
        TempStr pageUrl = FileToVirtualUrlTemp(ft.filePath, baseDir, isHtml);
        if (!flattenRoot) {
            AppendFileTocTraceItem(tocTrace, ft.filePath, pageUrl, pageNo);
        }

        for (MarkdownHeadingItem& hi : ft.headings) {
            TempStr destUrl = pageUrl;
            if (hi.anchor) {
                destUrl = str::JoinTemp(pageUrl, fmt("#%s", hi.anchor));
            }
            BrowserTocTraceItem hItem;
            hItem.title = str::Dup(hi.title);
            hItem.url = str::Dup(destUrl);
            hItem.level = flattenRoot ? hi.level : (hi.level + 1);
            hItem.pageNo = pageNo;
            VecAppend(tocTrace, hItem);
        }
    }

    for (MarkdownFileToc& ft : fileTocs) {
        str::Free(ft.filePath);
        for (MarkdownHeadingItem& hi : ft.headings) {
            str::Free(hi.title);
            str::Free(hi.anchor);
        }
        VecReset(ft.headings);
    }

    TocTree* res = BuildBrowserTocTree(arena, tocTrace);
    FreeTocTrace(tocTrace);
    return res;
}

static void MarkdownTocBuildFinished(MarkdownTocBuildTask* task) {
    AutoDelete<MarkdownTocBuildTask> delTask(task);
    ScopedMutex scope(&task->lock);
    MarkdownModel* mm = task->model;
    if (mm) {
        mm->tocBuildTask = nullptr;
    }
    if (!mm) {
        return;
    }
    mm->SetToc(task->tocTree);
    task->tocTree = nullptr;
}

static void MarkdownTocBuildThread(MarkdownTocBuildTask* task) {
    Arena* tocArena = ArenaNew();
    task->tocTree = BuildFullToc(tocArena, task->pages, task->baseDir, task->isHtml, task->singleDocMode);
    if (!task->tocTree) {
        ArenaDelete(tocArena);
    }
    auto fn = MkFunc0(MarkdownTocBuildFinished, task);
    uitask::Post(fn, "MarkdownTocBuildFinished");
}

void MarkdownModel::RebuildTocAsync() {
    if (tocBuildTask) {
        ScopedMutex scope(&tocBuildTask->lock);
        tocBuildTask->model = nullptr;
        tocBuildTask = nullptr;
    }
    auto* task = new MarkdownTocBuildTask;
    task->model = this;
    task->pages = pages;
    task->baseDir = str::Dup(baseDir);
    task->isHtml = isHtml;
    task->singleDocMode = !isHtml && !(gSettings && gSettings->markdownUI.folderBookMode);
    tocBuildTask = task;
    auto fn = MkFunc0(MarkdownTocBuildThread, task);
    ThreadHandle th = StartThread(fn, StrL("MarkdownTocBuild"));
    SafeCloseThreadHandle(&th);
}

void MarkdownModel::ReloadContent(bool rebuildToc) {
    UpdateTheme();
    if (rebuildToc) {
        RebuildTocAsync();
    }
}

void MarkdownModel::OnReaderState(int words, int readMin, int scrollPct, int headingIdx) {
    wordCount = words;
    readMinutes = readMin;
    scrollPercent = scrollPct;
    activeHeadingIdx = headingIdx;
    if (cb) {
        cb->MarkdownStateChanged(this);
    }
}

// take ownership of a newly built TOC and let the UI show it. The old tree is
// deleted only after the UI dropped its references to it (TocChanged rebuilds
// the tree view, which holds TocItem pointers).
void MarkdownModel::SetToc(TocTree* newToc) {
    if (!newToc) {
        return;
    }
    TocTree* old = tocTree;
    tocTree = newToc;
    if (cb) {
        cb->TocChanged(this);
    }
    DestroyOwnedTocTree(old);
}

bool MarkdownModel::Load(Str fileName) {
    // a path that doesn't exist would otherwise open as the sibling .md files of
    // whatever directory it names, with the missing file itself as a 404 page
    if (!file::Exists(fileName)) {
        return false;
    }
    str::ReplaceWithCopy(&this->fileName, fileName);
    str::ReplaceWithCopy(&baseDir, path::GetDirTemp(fileName));
    isHtml = IsHtmlFileType(GuessFileType(fileName, true));
    bool folderMode = !isHtml && gSettings && gSettings->markdownUI.folderBookMode;

    StrVec mdFiles;
    if (isHtml || !folderMode) {
        mdFiles.Append(fileName);
    } else {
        CollectMarkdownFiles(baseDir, fileName, false, mdFiles);
    }
    if (len(mdFiles) == 0) {
        return false;
    }

    pages = mdFiles;
    if (!isHtml && !folderMode) {
        // Standalone reader mode: wait for background heading TOC directly so we
        // don't flash a single-filename placeholder row.
        tocTree = nullptr;
    } else {
        Arena* tocArena = ArenaNew();
        tocTree = BuildFilesOnlyToc(tocArena, pages, baseDir, isHtml);
        if (!tocTree) {
            ArenaDelete(tocArena);
        }
    }

    RebuildTocAsync();

    // Prefer path::IsSame: DirIter paths may differ from the open path in
    // case, separators, or long/short form, so StrVec::Find can miss.
    int openedIdx = -1;
    for (int i = 0; i < len(pages); i++) {
        if (path::IsSame(pages[i], fileName)) {
            openedIdx = i;
            break;
        }
    }
    currentPageNo = openedIdx >= 0 ? openedIdx + 1 : 1;
    currentPageUrl = {};
    return true;
}

MarkdownModel* MarkdownModel::Create(Str fileName, DocControllerCallback* cb) {
    auto* mm = new MarkdownModel(cb);
    if (!mm->Load(fileName)) {
        delete mm;
        return nullptr;
    }
    return mm;
}
