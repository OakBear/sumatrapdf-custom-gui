# Git 中 Commit、Branch 与 Tag 说明（以及 `Alt+Y` 分叉排查记录）

## 1. 先回答：为什么之前的 `Alt+Y` 没有出现在 `master` 源码里？

仓库 `OakBear/sumatrapdf-custom-gui` 的真实提交拓扑如下：

```text
20d355c (2026-11-20, branch: master HEAD) chore(dist): 仅保留最新 preview 的校验值
   │
   ├── 9a80ef2 (2026-12-03, tag: recent-pdf-switcher-preview-1) Add configurable recent PDF tab switching
   │      │
   │      └── 9a63855 (2026-12-04, tag: recent-pdf-switcher-preview-2) Fill recent PDF candidates after session restore
   │
   └── (之前克隆只拉取了 master 分支 20d355c，所以没带出 9a80ef2 / 9a63855；
        现已合并进当前代码，再推回 master 后将汇合为一条主线)
```

原因在于：**`Alt+Y` 最近 PDF 快速切换功能（`9a80ef2`、`9a63855`）当时只打了 Tag（`recent-pdf-switcher-preview-1` / `preview-2`）用于发布 GitHub Release，并没有把那两个 Commit 合并/快进回 `master` 分支。**

因此：
- 在 GitHub 网页切到 Tag `recent-pdf-switcher-preview-2` 时，代码是有的；
- 但直接 `git clone` 仓库默认只会检出默认分支 `master`（停在 `20d355c`），于是就漏掉了那条分叉上的 `Alt+Y`。

---

## 2. 什么是 Commit、Branch 和 Tag？

可以把 Git 历史理解成一张只增不改的“版本链”（DAG）：

| 概念 | 本质 | 是否会移动 | 典型用途 |
| --- | --- | --- | --- |
| **Commit（提交）** | 代码在某个时刻的**快照节点**（如 `20d355c`、`9a80ef2`），记录父提交指针与改动内容 | **永不改变**（改内容就会生成新的哈希） | 保存一次完整改动、回溯 diff、构建基线 |
| **Branch（分支）** | 指向某个 Commit 的**会移动指针**（如 `master`、`feat/markdown-workspace`） | **会移动**：每次在新分支上 `git commit`，分支指针自动往前推进一格 | 持续开发、功能分支协作、`git clone` 默认检出的主线 |
| **Tag（标签）** | 钉死在某个 Commit 上的**只读里程碑书签**（如 `recent-pdf-switcher-preview-2`） | **固定不动**：之后再做新 Commit，Tag 仍指着原提交 | 版本发布、GitHub Releases 挂接编译好的 `.exe` 附件 |

### 最常见误区：在“游离 HEAD（detached HEAD）”上开发然后只打 Tag

如果在某个 Commit 上直接提交并只 `git tag vX` + `git push origin vX`，而不合并回任何分支（比如 `master`）：
- GitHub 上确实能通过 Release/Tag 看到那次提交；
- 但 `master` 分支指针还留在旧提交上，别人或你自己下次 `git clone` 仍拿不到新功能。

---

## 3. 本仓库轻量级更新建议（哪些进 Git，哪些不进 Git）

### 必须进 Git（轻量化源码层，总计仅数 MB）
1. **`local/` 中的修改文件与对应 `.patch`**：
   - 包含相对上游 SumatraPDF `075b05ce` 的完整覆盖源码与 unified diff 补丁（C++ `.cpp`/`.h` 与 `.patch`）。
   - 未改动的文件不保留副本，保证仓库干净。
2. **`md-assets/`（约 679 KB）**：
   - Markdown 离线语法高亮与公式渲染所需的 `highlight.min.js`、`katex.min.js`、`katex.min.css`、`katex-auto-render.min.js` 与少量 KaTeX 字体。
3. **构建与辅助脚本**：
   - `adapt-ninja.py`、`pack-static.py`、`.gitignore`、`dist/SHA256SUMS-markdown.txt`、说明文档（如本文件）。

### 绝对不要进 Git 的大文件
- **`dist/*.exe`（约 22 MB）**、**`tree/` 构建中间树（数百 MB）**、**`*.obj` / `*.lzsa` / `*.log` / `wine/`**：
  - 已在 `.gitignore` 中排除；每次链接时间不同都会让 `.exe` 整体变化，反复提交会让 `.git` 历史迅速膨胀。
  - 编译好的单文件 EXE 只在本地分发或作为 **GitHub Release 附件** 随 **Tag** 发布，仓库内只保留几十字节的 `dist/SHA256SUMS-markdown.txt`。

---

## 4. 日常推荐工作流（不再出现“功能留在 Tag 丢在 master”）

1. **平时改动落回分支（Commit -> Branch）**：
   - 小改动直接在 `master` 上 `git commit && git push origin master`；
   - 大功能新建分支 `git switch -c feat/xxx`，完成后 `git merge --no-ff` 或 Squash 合回 `master` 并推送。
2. **要对外发可下载 EXE 时再打 Tag（Tag -> GitHub Release）**：
   - 先确保功能已经合入 `master` 并推到远端；
   - 再针对当前稳定 Commit 打标签并上传产物：
     ```sh
     git tag -a markdown-workspace-v1 -m "Markdown workspace + Alt+Y + tab isolation"
     git push origin markdown-workspace-v1
     gh release create markdown-workspace-v1 dist/SumatraPDF-static-markdown.exe dist/SHA256SUMS-markdown.txt
     ```
