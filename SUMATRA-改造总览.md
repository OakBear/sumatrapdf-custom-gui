# SumatraPDF 本地改造总览：架构、修改与编译

> 本文把三件事合成一份可检索的文档：**上游架构**、**我们改了什么**、**怎么编译出来的**。
> 证据约定：**观察**（有代码/日志/测量为证）、**推导**（由代码逻辑推出）、**未知**（未验证）。

## 0. 三十秒版本

| 项 | 内容 |
| --- | --- |
| 目标 | 在 Linux 上产出可在 Windows 运行的单个 EXE，并加入会话可靠性、时间戳、缓存上限等改造 |
| 上游 | SumatraPDF `075b05ce7cfe3fd0ce1eec9cdff2ae8ea00c6e53`，未改动 |
| 产物 | `sumatrapdf-build/tree/out/rel64/SumatraPDF-static.exe`，21,796,864 字节（含 PDF 书签脚本的内嵌资源包，见 §10）|
| 校验值 | SHA-256 `3a626d1155f0c0318ea404d8f8f0a4cc7a185c3072796f35ad39010c56f14c8b`（同源码重建哈希可能不同：PE 头 `TimeDateStamp` 每次链接都会变；加入书签脚本前的版本哈希为 `13ca795be2a0d64c7eb65aabf82a71a479f6b6581ad34725f74606c0b239dc49`，备份为 `tree/out/rel64/SumatraPDF-static-no-bookmark-scripts.exe`）|
| 工具链 | LLVM 19.1.7（clang-cl/lld-link/llvm-lib/llvm-rc）+ 微软 CRT 14.44.17.14 + Windows SDK 10.0.26100（xwin 下载）|
| 构建方式 | Wine 跑上游 Premake/MakeLZSA，Linux 原生 Ninja 驱动编译与静态链接 |
| 验证级别 | Wine 运行时验证通过；Windows 11 真机仅人工确认可用，崩溃路径未取证 |

## 1. 产物与差异一览

额外补丁全部在 `sumatrapdf-build/local/`，每个都有同名 `.patch`，可从上游原文逐字节重建：

| 补丁 | 上游文件 | 目的 |
| --- | --- | --- |
| `Gfx.patch` | `src/gui/Gfx.cpp` | 默认图形后端由 Direct2D 改为 GDI+（绕开崩溃路径）|
| `Settings.patch` / `Settings_h.patch` | `src/Settings.cpp` / `Settings.h` | 文档状态新增 `LastOpenedUtc` |
| `SumatraPDF.patch` | `src/SumatraPDF.cpp` | 时间戳记录、定时快照、恢复守卫、缓存定时清理 |
| `AppSettings.patch` | `src/shared/AppSettings.cpp` | 恢复期间禁写、原子写入与长路径回退、保留时间戳字段 |
| `RenderCache.patch` / `RenderCache_h.patch` | `src/shared/RenderCache.{h,cpp}` | 缓存字节预算 + 空闲清理 |
| `EngineMupdf.patch` | `src/shared/EngineMupdf.cpp` | MuPDF store 由 256 MiB 改为 64 MiB（实验，未显示收益）|
| `unrar.patch` / `heic.patch` / `libwebp.patch` / `ReadAloud_win.patch` | `ext/` 与 `src/shared/` | 让 clang-cl 能编译（SSSE3 调用约定、SIMD、`Color` 宏冲突）|
| `TableOfContents.patch` / `FavoritesCommon.patch` / `AddFavoriteDialog.patch` / `SidebarPanel.patch` / `Menu.patch` / `MenuDefs.patch` / `Commands.patch` | `src/TableOfContents.cpp`、`src/AddFavoriteDialog.cpp`、`src/SidebarPanel.cpp`、`src/Menu.cpp`、`src/shared/{FavoritesCommon,MenuDefs,Commands}.cpp` | Ctrl+B 书签合并进 F12 面板，并提供四个「加书签」入口（见 §3.8）|

## 2. 上游架构速览

### 2.1 目录分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| 基础库 | `src/base/` | 字符串/文件/窗口/线程/日志/PE 资源等基础设施，跨平台 |
| GUI 框架 | `src/gui/` | 自绘控件、布局、绘图后端（Direct2D/GDI+）、平台抽象 |
| 文档与渲染 | `src/shared/`（322 个文件）| 引擎封装、`DisplayModel`、`DocController`、`RenderCache`、搜索、注释、会话 |
| 应用层 | `src/*.cpp` | 主窗口、标签页、对话框、命令、安装器、崩溃处理 |
| 第三方 | `ext/`（1331 个 C/C++ 源文件）| MuPDF、FreeType、HarfBuzz、libjpeg-turbo、OpenJPEG、JBIG2、Tesseract 等 |

### 2.2 关键对象关系

```text
MainWindow ── owns ──> WindowTab ──> DocController ──> DisplayModel ──> EngineBase
     │                     │                │                 │              │
     │                     │                │                 │              └─ EngineMupdf（每文档一个 fz_context）
     │                     │                │                 └─ 页面布局、可见性、缩放
     │                     │                └─ 导航/搜索/选区
     │                     └─ 标签状态、文件路径、加载状态
     └─ 菜单/工具栏/画布

全局单例：RenderCache（渲染线程池 + 位图缓存）、gWindows、gSettings
```

### 2.3 两条主要数据流

**打开文档**：命令行/文件对话框 → `LoadDocument` → 猜类型 → 创建 Engine → `DisplayModel` → `LoadDocumentFinish`（写历史、更新界面）→ `RenderCache::RequestRendering` → 渲染线程产位图 → 画布绘制。

**会话持久化**：状态变化 → `ScheduleSaveSettings()`（合并短时间内的多次请求）→ `SaveSettings(force)` 序列化 `gSettings` → 写 `SumatraPDF-settings.txt`；启动时读取并 `RestoreSession`。

## 3. 我们的修改

### 3.1 图形后端默认 GDI+

| 项 | 内容 |
| --- | --- |
| 位置 | `local/Gfx.cpp`（上游 `src/gui/Gfx.cpp:345`）|
| 改动 | `bool gUseDirect2D = true;` → `false` |
| 原因 | Direct2D 路径在 Wine 与用户的 Windows 11 上都表现为启动即失败/黑屏 |
| 回退 | 项目自带 GDI+ 实现（`GfxGdiplus`），功能等价、性能略低 |
| 证据 | 禁用 `d2d1` 后 Wine 不再崩溃；GDI+ 版可正常渲染 |
| 风险 | 未修复 Direct2D 缺陷，只是不再默认走它；高 DPI 下文字度量略有差异 |

### 3.2 记录最后打开时间

| 项 | 内容 |
| --- | --- |
| 数据 | `FileState.lastOpenedUtc`（UTC 字符串，形如 `2026-11-07T13:38:51Z`）|
| 声明 | `local/Settings.h` |
| 注册 | `local/Settings.cpp:844`：字段表新增一项，`fieldCount` 36 → 37，名字表追加 `LastOpenedUtc` |
| 写入 | `local/SumatraPDF.cpp:3387` `RememberPdfViewed()`：只对真实 PDF、非临时文件、非快速预览记录 |
| 触发点 | 打开完成（`LoadDocumentFinish`）、切换标签（`LoadModelIntoTab`）、恢复会话后每个窗口的当前标签（`SumatraPDF.cpp:17527`）|
| 保留策略 | `AppSettings.cpp:1839`：清理历史时即使 `RememberStatePerDocument=false` 也保留该字段 |

守卫条件（代码原样）：

```cpp
if (!tab || (!duringStartup && gIsStartup) || gPluginMode || tab->skipHistory ||
    !tab->win || tab->win->isQuickLook || !SettingsRememberOpenedFiles() ||
    IsOpenCachePath(tab->filePath) || path::IsEphemeralHostFile(tab->filePath) ||
    !tab->AsFixed() || !EngineMupdfIsPdf(tab->AsFixed()->GetEngine()))
    return;
```

### 3.3 定时快照

| 项 | 内容 |
| --- | --- |
| 位置 | `local/SumatraPDF.cpp:15258` `OnSessionSnapshotTimer`、`:17630` 创建定时器 |
| 周期 | 3 分钟（`SetTimer(nullptr, 0, 3*60*1000, ...)`）|
| 条件 | `!gIsStartup && !gDontSaveSettings && len(gWindows) > 0` 才写盘 |
| 附带 | 同时调用 `gRenderCache->TrimIdleEntries()`（见 3.6）|
| 证据 | 把周期临时改为 10 秒的测试版：36 秒内日志 3 次触发，每次伴随 `SaveSettings` |
| 风险 | 定时器是线程定时器，不随窗口关闭取消；程序退出时显式 `KillTimer` |

### 3.4 多窗口恢复守卫

| 项 | 内容 |
| --- | --- |
| 标志 | `gRestoringSessionSnapshot`（定义在 `AppSettings.cpp:86`，`SumatraPDF.cpp:3384` 引用）|
| 置位 | `SumatraPDF.cpp:17338`，进入恢复循环前 |
| 禁写 | `AppSettings.cpp:707`：`SaveSettings()` 在恢复期间直接返回，避免半恢复状态覆盖磁盘 |
| 解除 | `SumatraPDF.cpp:17444`：所有窗口恢复成功后解除并立即 `ScheduleSaveSettings()` |
| 代价 | 恢复被中断（会话代数变化/窗口被关）时本次运行不再保存设置——有意的保守策略 |
| 证据 | 两窗口各自打开 PDF，退出后 `SessionData` 含 2 个窗口；重启恢复出 2 个窗口 |

### 3.5 设置文件的原子写入与长路径回退

| 项 | 内容 |
| --- | --- |
| 位置 | `local/AppSettings.cpp:786-812` |
| 做法 | 同目录临时文件写入 → `file::RenameReplace` 原子发布；失败删除临时文件，旧设置保持完整 |
| 长路径 | `GetTempFileNameW` 受 `MAX_PATH` 限制；失败时回退为直接就地写入并记日志 |
| 原因 | 断电/强杀时避免留下半个设置文件；长配置目录下也不能让保存静默失效 |
| 风险 | 回退路径不是原子的（与上游行为一致）|

### 3.6 渲染缓存字节预算 + 空闲清理（借鉴 PDF-XChange）

| 项 | 内容 |
| --- | --- |
| 位置 | `local/RenderCache.{h,cpp}` |
| 预算 | `CacheBudgetBytes()` 返回 256 MiB（软上限）|
| 统计 | 每个条目 `byteSize`，`RenderCache.cachedBytes` 随增删维护 |
| 淘汰顺序 | 同文档不可见页 → 旧缩放/旋转 → 屏幕外瓦片 → 其他文档中**最久未绘制**条目 |
| 空闲清理 | `lastUse` 超过 5 分钟且页面不可见则丢弃；`TrimIdleEntries()` 由 `Add()` 与 3 分钟定时器调用 |
| 安全边界 | 只丢缓存；`refs>1` 与当前可见页永不驱逐；不触碰文档/注释 |
| 证据 | 64 MiB 实验版连翻 120 页：RSS 194 → 142 MB；TTL 20 秒实验版静置 70 秒：130 → 122 MB，日志 `dropped 13 idle entries (29 MB)` |
| 现状 | 正式版 256 MiB 在该负载下无变化（工作集约 66 MB），作用是限制最坏情况 |

### 3.7 MuPDF store 上限实验（负结果）

| 项 | 内容 |
| --- | --- |
| 位置 | `local/EngineMupdf.cpp:3535`：`fz_new_context(..., 64 MiB)`（上游为 `FZ_STORE_DEFAULT` 256 MiB）|
| 假设 | 更小的逐文档缓存能降低多文档内存 |
| 实测 | 5 个 PDF，256 MiB vs 64 MiB：130,964/132,096 对 132,252/132,300 KB，无差异 |
| 结论 | 该预算只在文档大到接近 256 MiB 时才生效；当前保留实验值，可改回 `FZ_STORE_DEFAULT` |

### 3.8 书签（Ctrl+B）语义改造

上游 Ctrl+B 是 `CmdFavoriteAdd`「Add to favorites」，写 settings 的 `Favorites` 段；F12 才是「Bookmarks」，显示的是 PDF 自带 `/Outlines`，只读。Favorites 面板默认关闭，所以存了书签界面毫无反馈。本次把 Favorites 当作**用户书签**，合并进 F12 面板。

| 项 | 内容 |
| --- | --- |
| 位置 | `local/TableOfContents.cpp`（主体）、`local/shared/FavoritesCommon.cpp`、`local/AddFavoriteDialog.cpp`、`local/SidebarPanel.cpp`、`local/Menu.cpp`、`local/shared/{MenuDefs,Commands}.cpp` |
| 模型 | `BookmarksModel : TreeModel`，`ChildCount/ChildAt` = 书签项 + `/Outlines` 各项；书签用 `TocItem` 包装，`id >= kBookmarkItemIdBase` 区分，`destNotOwned` 避免释放引擎数据 |
| 交互 | 点击书签行 → `JumpToFavorite()`（页码 + 滚动位置 + 章节）；右键 →「Remove Bookmark」→ `DelFavorite()` |
| 添加入口 | `Ctrl+B`；页面右键「Add Bookmark (page N)　Ctrl + B」；**书签面板空白处右键「Add Bookmark (page N)」**；菜单栏 Bookmarks → Add Bookmark。全部走 `CmdFavoriteAdd`，命名框按钮已改为 `Add Bookmark` |
| 可用性 | `IsSidebarViewAvailable(Bookmarks)` 与菜单 `HasToc()` 判断放宽为 `HasToc() \|\| HasUserBookmarks()`，无目录文档也能有书签面板 |
| 自动展开 | 首个书签落盘后按 `ShowToc` 自动打开面板 |
| 刷新 | `UpdateFavoritesTreeForAllWindows()` 挂钩 → `uitask::Post` 延后重建；重建前 `ShowWindow(SW_HIDE)`、之后 `SW_SHOW` |
| 零回归 | 文件无书签时直接返回原 `TocTree`，模型与上游完全一致 |
| 未做 | 不写回 PDF（要写 `/Outlines` 走 §10 的 MuPDF JS 路线）；过滤框不参与过滤书签；无重命名/拖拽 |
| 证据 | 面板空白处右键 → Add Bookmark (page 2) → 命名框 [Add Bookmark] → 面板顶部出现 `demo 2`；无目录 200 页 PDF：Ctrl+B 后自动出现 `beta 4`；自制目录 PDF：`alpha 2` 在 `Chapter 1/1.1/2` 之上；点击从第 1 页跳到第 2 页；右键删除后设置清空、行消失、目录 3 行无重影；无目录无书签文档 F12 行为与上游一致 |

踩到的坑：删除书签时若直接删行重建，可见的原生 TreeView 会保留旧行（删掉的那行还在，整体上移一行，同时下方面板变黑）。`TVM_GETCOUNT` 已经是 3，说明数据正确、只是没有重绘；用 `RedrawWindow`（含 `RDW_UPDATENOW`、整帧）都无效，最后靠重建时**先隐藏控件再显示**解决。

### 3.9 clang-cl 兼容补丁

| 补丁 | 问题 | 处理 |
| --- | --- | --- |
| `unrar.patch` | SSSE3 函数在未检测 CPU 时被调用 | 仅在调用方确认支持后执行 |
| `heic.patch` / `libwebp.patch` | Clang SIMD 路径在交叉编译下不可用 | 改用原有标量实现（像素效果待验证）|
| `ReadAloud_win.patch` | WinRT 头的 `Color` 与项目类型冲突 | 局部改名 |

### 3.10 全篇自动裁剪（Briss 语义，local/BrissCrop.h + local/CropDialog.h）

Briss 的做法不是「量第一页，套到所有页」，而是**量全篇 → 按页面尺寸分组 → 每组一框 → 逐页应用**。本地实现复刻这条链路：

| 环节 | 实现 |
| --- | --- |
| 测量 | 每页按「长边约 2.3 pt/像素」渲染，并按页面尺寸放大、上限 1000 px（旋转强制 0，像素盒与未旋转页面对齐）——扫描件常是 3700 pt 的画布，固定 360 px 会把正文糊成一片灰、裁歪或裁掉整栏，转灰度后求内容包围盒。**墨迹判定是自适应的**：先取全图最暗值与 90 分位（纸张水平）得到对比度，再按 24×24 瓦片求各自的纸张水平（瓦片 75 分位，插值成连续背景图，并对全暗瓦片做下限钳制，避免把整幅图片当背景裁掉），像素比本瓦片纸张水平暗出 ≥15% 对比度才算墨。因此灰底、光照不均的扫描件按「纸」处理，白底黑字与 200 灰底黑字走同一条逻辑 |
| 收紧 | 带状检测器的窗口会外扩几像素，最后按「边缘整列/整行完全无墨则内收」收到真正的墨迹边界（只动真正为空的边，不会切掉任何有墨内容）|
| 分组 | 页面宽高相差 ≤ 1.5 pt 归为一组（扫描件同书常有 595×842 与 595.2×842.1 混排）|
| 组框 | 组内**最大内容尺寸**为该组统一框（保证任何一页都不被切）|
| 对齐 | 每页把组框**居中压在该页自己的内容上**（再夹到页面内）。等价于平移对齐：某页正文比别人低 4 pt，它的裁剪框也低 4 pt，于是所有页的正文出现在相同位置。纯并集不这样做，会让一处偏左上、一处偏右下的页把框撑大 |
| 应用 | 逐页矩形写进 PageInfo::contentBox（布局、渲染、命中测试共用），并置 contentBoxCalculated=true；DisplayModelApplyPageCrops() 负责这一层 |
| 预览（Briss 式）| 被裁掉的部分**不隐藏、不用对话框底色盖住**，而是把预览位图**混白到 55%**（原色保留 45%），仍看得清要裁掉什么，框内像素原样不动；只有需要裁时才做这份混合副本，整页不裁时直接贴图 |
| 持久化 | 分析完的每页裁剪矩形以"该页宽高的比例"存进 SumatraPDF-settings.txt 里该文档的 FileState（键 PageCrops，每页 4 个浮点数 x y dx dy）。重开文档时自动套用，**不用再分析**；PDF 本身完全不动。页数对不上（文件被改过）就不套用 |
| 原版/裁剪切换 | 命令「Original Pages / Cropped Pages」（命令面板 Ctrl+K 搜 Original）在"整页原版"和"已保存的裁剪"之间切换，即时生效、不重新分析。切到原版只是取消显示裁剪，保存的矩形还在，切回来立刻恢复 |
| 裁切目标 | 窗口里的「裁掉四周空白 / 只裁上下（宽屏）」是开关。默认**裁掉四周空白**（框=组内最大内容，四周都收）；切到**只裁上下**时框宽取整页宽、只按组内内容高度收上下——宽屏上吃屏的是高度，而且保持整页宽意味着排版行宽不变，只是上下白边没了。切换即时重算，不用重新分析 |
| 交互 | 裁剪窗口「分析全篇 (Briss)」以 40 ms 时间片在 WM_TIMER 里推进，边分析边显示进度；拖动某一页的框 → 该页保留用户拖出的矩形，同组其他页按新尺寸重新居中 |
| 性能（观察）| 向量页 200 页约 2 s（Wine 冷缓存）；扫描件慢在每页的 JPEG 解码：660 页 3700 pt 画布的《中国近代史下册》约 13 分钟（Wine），真实机器快数倍，期间 UI 可操作、可关闭窗口中止 |
| 内存（观察）| 扫描页每页解码后 17 MB，缓存的页显示列表会一直引用它，`fz_store` 不能回收被引用的条目：修复前 660 页文档分析到 40% 已涨到 5 GB 还在涨。现每分析完一页就调用 `EngineMupdfTrimPageCaches()` 把其余页的显示列表交还，峰值稳定在 0.7–0.9 GB（Wine，含 Wine 自身开销）并不再增长 |
| 证据（观察）| 12 页 / 3 种尺寸样本：分组 3 组；第 1 组上边距 11 pt（因第 3 页有页眉，组框抬到页眉处，页眉完整保留）；第 7 页（500×700）与第 11 页（横版）各用自己组框；9 页错位样本（内容在页面上偏移 ±20 pt，最大内容 420×610）：组框 422×612，第 1 页裁剪左边距 57、第 3 页 78，差值正好等于两页内容的偏移量 |
| 未做 | 不写回 PDF 的 CropBox；逐页裁剪只在会话内，重开文件要再点一次「分析全篇」；不做缩放（要把每页内容缩到同一尺寸，需要「源矩形 ≠ 目标矩形」的排版能力，属另一层改造）；不做倾斜校正；「只裁上下」是把整页宽保留、只收上下，若原页上下边缘本身有墨（印刷出血、扫描阴影贴边），那就裁不动——这本书正是这样：右侧扫描图从 y=0 一直到底，上下没有可裁的空白，实测 7 个样本页上/下边距都是 0 pt |

### 3.11 Alt+Y 最近文档：PDF 与 Markdown 各自回溯 8 项

`Alt+Y`（按住 Alt 连按 Y 正向、`Alt+Shift+Y` 反向，松开 Alt 落到选中项、Esc 取消）在命令面板里打开「最近文档」列表。列表**按当前标签页的文档类别分开**：在 PDF 标签上只列最近 8 个 PDF，在 Markdown 标签上只列最近 8 个 Markdown，两类互不挤占。

| 环节 | 实现 |
| --- | --- |
| 类别判定 | 当前标签是 Markdown（`MarkdownModel` 且非 HTML 输出）→ Markdown 列表，否则按 PDF 列表（Home、图片等非 PDF/Markdown 标签退回 PDF 列表，保持原行为）|
| 深度 | 复用既有设置 `RecentPdfTabLimit`（默认 8；0 关闭该快捷键，上限 100），两类共用一个深度值 |
| 独立性 | 依据每窗口的选择历史 `tabSelectionHistory`（MRU，无长度上限）按类别过滤：PDF 与 Markdown 不会互相把对方挤出历史，各能回溯到自己的 8 项；不足时用同类别已打开的标签补齐（含上次会话恢复、尚未加载的标签）|
| 标题 | 列表标题随类别变化：`Recent PDFs` / `Recent Markdown` |
| 代码 | 只改 `local/CommandPalette.cpp`：`CollectRecentPdfTabs` → `CollectRecentDocTabs`，新增 `IsRecentTabPdf` / `IsRecentTabMarkdown` 两个判定；补丁 `local/CommandPalette.patch` |

验证（Wine 6.0.2 + Xvfb，`-appdata` 隔离目录，窗口 1400×1000）：

| 场景 | 结果 |
| --- | --- |
| 9 个 PDF 标签，当前 pdf-9 按 Alt+Y | 标题 `Recent PDFs`，列出 pdf-8 … pdf-1，计数 8 |
| 9 个 Markdown 标签，当前 md-9 按 Alt+Y | 标题 `Recent Markdown`，列出 md-8 … md-1，计数 8 |
| 5 PDF + 5 Markdown 交错打开，当前 md-5 | 只列 md-4 … md-1（4 项），无 PDF |
| 同窗口切到 PDF 标签再按 Alt+Y | 只列 pdf-5 … pdf-1（5 项），无 `.md` |

未做：历史仍是**每窗口一份**，不是跨窗口的全局历史；深度沿用 `RecentPdfTabLimit`，没有给两类各配独立设置；Wine 缺字体，Markdown 页面本身在该环境显示不出文字，但不影响列表内容与切换行为。

### 3.12 PPTX 固定版式阅读（local/PptxToPdf.h，M0）

**目标**：`.pptx` 按「一张幻灯片 = 一页」的固定版式阅读，保留原来的位置、配色、字号与图片；文字必须可选、可搜、可复制，而不是 MuPDF `office.c` 那种把整份演示压成一页的纯文本流。

| 项 | 内容 |
| --- | --- |
| 现状（上游） | `ext/mupdf/source/html/office.c` 把 docx/xlsx/pptx 线性化成流式 HTML：无图片、无表格、无版式，pptx 只出 1 页 |
| 方案 | 自己解析 OPC（zip）包，用 MuPDF 的 PDF 写接口重建一页一页的 PDF，再把 PDF 交给现有引擎；tab、最近文档、书签、打印、放映全部沿用 PDF 路径 |
| 实现 | 新增 `local/PptxToPdf.h`（头文件，被 `local/EngineMupdf.cpp` `#include`，不改 Premake 文件表）；`CreateEngineMupdfFromFile` 与 `CreateEngineMupdfFromData` 在 `kind == FileType::Pptx` 时先转 PDF 再按 PDF 打开，随后 `SetFilePath(原始 .pptx)`，使标题/历史/设置仍指向原文件 |
| 版式 | 页面尺寸与页序（`p:sldSz`、`sldIdLst` + `presentation.xml.rels`）；背景 slide → layout → master 继承，支持 `p:bgPr` 纯色/渐变（取首尾均值）、`p:bgRef`（主题 `bgFillStyleLst` + 引用色的 lumMod/tint/shade 变换）、整页图片背景（`p:bgPr/a:blipFill`）；母版与版式的**非占位符装饰形状**画在幻灯片之下，`showMasterSp="0"` 可关闭 |
| 形状 | `p:sp`/`p:pic`/`p:grpSp`/`p:cxnSp`/`p:graphicFrame`；prstGeom 的 rect/roundRect/ellipse/line（其余按矩形）；纯色填充、两段渐变（均值近似）、描边、alpha；**`p:style`**（`fillRef`/`lnRef`/`fontRef` → 主题 `fillStyleLst`/`lnStyleLst`，PowerPoint 自动形状几乎都靠它上色）；图片 `srcRect` 裁切；组合变换；占位符坐标从 layout/master 继承（`ctrTitle`≈`title`、`obj`≈`body`），找不到坐标时按类型给默认区域，**绝不静默丢文本** |
| 文本 | 字号/粗斜体/下划线/颜色/主题字体（`+mn-lt` 等）、段内多 run、`a:br` 硬换行、对齐、项目符号、内边距、垂直锚点、`wrap="none"`、normAutofit 缩放；默认字号取母版 `txStyles` 的 titleStyle/bodyStyle/otherStyle |
| 表格 | `a:tbl`：列宽（`tblGrid`，按框宽缩放）、行高、`gridSpan`/`hMerge`/`vMerge`、单元格填充（`tcPr`）、显式边框（`lnL/R/T/B`，无则浅色默认网格）、内边距与文字；图表/SmartArt 画一个浅色占位框标出位置 |
| 字体 | 系统字体优先（`fz_load_system_font`，fallback 链 Arial/Helvetica/DejaVu/Segoe UI/YaHei…），逐字符 CJK 回退；**转换器自建的 `fz_context` 必须自己调用 `install_load_windows_font_funcs`**（SumatraPDF 的平台字体加载器是按 ctx 安装的），否则 `fz_load_system_font` 静默返回 NULL、文字全部消失——真机首版正是这个 bug；`SUMATRA_PPTX_FONT=<字体文件>` 可强制统一字体（测试用） |
| 输出 | `pdf_page_write` + `pdf_add_page` 建页，`pdf_subset_fonts` 做子集化（页号 0 基），序列化到内存后由宿主 `file::WriteFile` 落盘（MuPDF 自己的文件输出在本环境打不开部分 Windows 临时路径）|
| 失败策略 | 逐形状 `fz_try` 隔离：单个形状/图片/表格出错只跳过它；整体失败（读不出包、0 页）回退到上游的线性化文本渲染，不阻断打开 |
| 归类 | `.pptx` 归入 PDF 栏：`local/Tabs.cpp` 的 `IsWindowTabPdf` 与 `local/CommandPalette.cpp` 的 `IsRecentTabPdf` 把 `.pptx` 也视作 PDF（转换后引擎本身就是 PDF），竖排标签列表与 Alt+Y 的 PDF 历史都包含演示文稿 |
| 验证 | 自制 16:9 三页 `office-reader/deck.pptx`（主题色 + 母版/版式继承 + `ctrTitle` + `bgRef` 深色页 + 母版装饰 + `showMasterSp="0"` + `p:style` 形状/连接线 + 表格含合并单元格 + PNG `srcRect` + 图片背景 + 图表占位），**不设任何环境变量**：GUI 3 页、`Ctrl+A` 整篇高亮、`Ctrl+C` 文本入剪贴板；截图 `office-reader/shot-deck-{1,2,3}.png`、`shot-pptx-*.png` |
| 已知限制 | 图表（`c:chart`）与 SmartArt 只占位不绘制；表格样式（`tblPr/tableStyleId`）不解析，仅显式 `tcPr` + 默认网格；渐变取均值；旋转/翻转、阴影/发光、动画与切换、图片重上色、形状图片填充（`p:sp` 的 `blipFill`）未实现；TTC/CJK 字体整份嵌入时输出偏大；临时 PDF 落在 `%TEMP%`，未做磁盘缓存与清理；演示文稿视为只读，转换结果永不写回 `.pptx` |
## 4. 会话恢复时序

```text
启动
  ├─ 读 settings → gInitialSessionData
  ├─ restoreSession ? 对每个窗口:
  │     CreateAndShowMainWindow → RestoreTabOnStartup → TabsSelect
  │     （此期间 gRestoringSessionSnapshot = true，SaveSettings 直接返回）
  ├─ 全部成功 → gRestoringSessionSnapshot = false → ScheduleSaveSettings
  └─ 任一失败/被中断 → 保持 true，本次运行不再写设置

运行中
  ├─ 打开/切换标签 → RememberPdfViewed → lastOpenedUtc → ScheduleSaveSettings
  └─ 每 3 分钟 → OnSessionSnapshotTimer → SaveSettingsNow + TrimIdleEntries
```

## 5. 编译体系

### 5.1 工具链

| 组件 | 版本 | 来源 |
| --- | --- | --- |
| clang-cl / lld-link / llvm-lib / llvm-rc | 19.1.7 | conda-forge（清华镜像），micromamba 安装 |
| MS CRT | 14.44.17.14 | `xwin 0.10.0` 从微软 VS 清单下载 |
| Windows SDK | 10.0.26100 | 同上 |
| Ninja | 1.13.2 | 官方 release |
| NASM | 2.16.03 | 源码本地编译 |
| Wine | 6.0.2 | 系统安装，用于 Premake / MakeLZSA / 运行测试 |

### 5.2 流水线

```text
premake5.exe (Wine) → tree/.work/ninja/*.ninja
        ↓ adapt-ninja.py（路径重定向、丢弃不可用目标、库名大小写别名）
tree/.work/linux/*.ninja
        ↓ ninja -j4
clang-cl /c → .obj ；llvm-lib → .lib ；MakeLZSA (Wine) → 内嵌 PAK
        ↓ lld-link /MT
out/rel64/SumatraPDF-static.exe
```

规模（实测）：rel64 配置 280 个构建目标；最终链接 276 个 `.obj` + 27 个 `.lib` → 1 个 EXE；整个图含所有配置 5961 条 build 语句。

### 5.3 单文件是怎么来的

- `/MT` 静态 CRT；所有第三方库以 `.lib` 形式静态链接；
- 导入表只有系统 DLL（`KERNEL32`、`USER32`、`gdiplus`…），没有 `VCRUNTIME140.dll`、没有 `mupdf.dll`；
- 字体/翻译/JS 通过 `pack-static.py` 打成 PAK 资源嵌入。

### 5.4 本地文件是怎么进入构建的

| 方式 | 文件 | 说明 |
| --- | --- | --- |
| 符号链接到 `local/` | `Settings.h`、`Settings.cpp`、`SumatraPDF.cpp`、`shared/AppSettings.cpp`、`shared/EngineMupdf.cpp`、`shared/RenderCache.{h,cpp}` | `tree/src` 下是指向 `local/` 的绝对符号链接，改 `local/` 即改构建输入 |
| 构建图重定向 | `gui/Gfx.cpp`、`shared/ReadAloud_win.cpp` | `adapt-ninja.py` 把输入路径改到 `local/` |
| 上游原样 | 其余文件 | `tree/src` 指向 `sumatrapdf/src` |

因此“改代码”的入口永远是 `local/`；`tree/src` 不要直接编辑（很多是链接）。

### 5.5 五个坑

| 坑 | 表现 | 处理 |
| --- | --- | --- |
| 改了 `premake5.lua`/增删源文件 | Ninja 不知道 | 重跑 Premake + `adapt-ninja.py` |
| 目录移动 | 绝对路径失效 | 重建符号链接与相对布局 |
| 库名大小写 | `Rstrtmgr.lib` vs `rstrtmgr.lib` | `build-static.sh` 的别名目录 |
| 新增依赖 | 缺头/缺库 | 用 xwin SDK 或自编 `.lib`，保持 `/MT` |
| 只在 Wine 验证 | 真机行为不同 | 关键改动必须在 Windows 复测 |

## 6. 验证体系

| 层级 | 问题 | 手段 |
| --- | --- | --- |
| L1 | 编过没有 | Ninja 退出码、产物存在 |
| L2 | 是否合法 PE | `llvm-readobj --file-headers --coff-imports` |
| L3 | 能启动吗 | 隔离 `WINEPREFIX` + `-appdata` 独立目录 |
| L4 | 画出来了吗 | `Xvfb` + `import` 截图 + 像素统计/OCR |
| L5 | 交互/语义对吗 | `xdotool` 发按键、读设置文件、日志断言 |

已执行的关键测试：

| 测试 | 结果 |
| --- | --- |
| 双窗口保存/恢复 | 2 个窗口，`LastOpenedUtc` 2 条 |
| 定时快照（10 秒测试版）| 36 秒 3 次触发 + `SaveSettings` |
| 缓存预算（64 MiB 测试版）| 连翻 120 页，缓存稳定 28 项/66 MB，RSS 194→142 MB |
| 空闲清理（20 秒测试版）| `dropped 13 idle entries (29 MB)`，RSS 130→122 MB |
| MuPDF store 对照 | 256 vs 64 MiB 无差异 |
| 页面渲染 | 截图含白底、灰边、红/蓝矢量块 |
| 书签合并（无目录 PDF）| Ctrl+B 后面板自动出现 `beta 4`，点击跳回第 4 页 |
| 书签合并（有目录 PDF）| `alpha 2` 在 `Chapter 1 / 1.1 / Chapter 2` 之上，点击第 1 页→第 2 页 |
| 删除书签 | 设置清空、行消失、目录 3 行无重影（重建前后 `TVM_GETCOUNT` 4→3）|

## 7. 补丁与复现

```sh
cd /cluster/home/it_stu171/rea/sumatrapdf-build
patch --batch -o local/SumatraPDF.cpp   ../sumatrapdf/src/SumatraPDF.cpp   < local/SumatraPDF.patch
patch --batch -o local/AppSettings.cpp  ../sumatrapdf/src/shared/AppSettings.cpp < local/AppSettings.patch
patch --batch -o local/Settings.cpp     ../sumatrapdf/src/Settings.cpp     < local/Settings.patch
patch --batch -o local/Settings.h       ../sumatrapdf/src/Settings.h       < local/Settings_h.patch
patch --batch -o local/RenderCache.cpp  ../sumatrapdf/src/shared/RenderCache.cpp < local/RenderCache.patch
patch --batch -o local/RenderCache.h    ../sumatrapdf/src/shared/RenderCache.h   < local/RenderCache_h.patch
patch --batch -o local/EngineMupdf.cpp  ../sumatrapdf/src/shared/EngineMupdf.cpp < local/EngineMupdf.patch
# 书签（Ctrl+B）改造
patch --batch -o local/TableOfContents.cpp       ../sumatrapdf/src/TableOfContents.cpp          < local/TableOfContents.patch
patch --batch -o local/AddFavoriteDialog.cpp      ../sumatrapdf/src/AddFavoriteDialog.cpp         < local/AddFavoriteDialog.patch
patch --batch -o local/SidebarPanel.cpp          ../sumatrapdf/src/SidebarPanel.cpp             < local/SidebarPanel.patch
patch --batch -o local/Menu.cpp                  ../sumatrapdf/src/Menu.cpp                     < local/Menu.patch
patch --batch -o local/shared/FavoritesCommon.cpp ../sumatrapdf/src/shared/FavoritesCommon.cpp  < local/FavoritesCommon.patch
patch --batch -o local/shared/MenuDefs.cpp       ../sumatrapdf/src/shared/MenuDefs.cpp          < local/MenuDefs.patch
patch --batch -o local/shared/Commands.cpp       ../sumatrapdf/src/shared/Commands.cpp          < local/Commands.patch
```

每个补丁都做过“应用后与 `local/` 副本逐字节比较”。

### 7.1 以后改一个功能的标准流程

```sh
cd /cluster/home/it_stu171/rea/sumatrapdf-build

# 1) 首次：从上游生成本地副本（以 Xxx.cpp 为例）
patch --batch -o local/Xxx.cpp ../sumatrapdf/src/Xxx.cpp < local/Xxx.patch

# 2) 编辑 local/Xxx.cpp

# 3) 增量构建（只重编受影响文件 + 链接）
bash build-static.sh

# 4) 冒烟：命令行渲染 / 无头 GUI
WINEPREFIX=/tmp/spw-pfx DISPLAY=:97 wine tree/out/rel64/SumatraPDF-static.exe \
    -log-to-file 'Z:\\tmp\\sp.log' 'Z:\\tmp\\t1.pdf'

# 5) 回写补丁
diff -u ../sumatrapdf/src/Xxx.cpp local/Xxx.cpp > local/Xxx.patch
```

注意：新增源文件或改 `premake5.lua` 后，必须先重跑 Premake 与 `adapt-ninja.py`，否则 Ninja 图里没有它。

## 8. 已知限制与未验证

- Windows 11 真机只人工确认“能用”，Direct2D 崩溃根因未取证（方法：`-log-to-file` 看 `InitDirect2D`、`%LOCALAPPDATA%\SumatraPDF-data\<sha1前6位>\crashinfo\*.dmp`、WER）。
- 恢复中断时本次运行不再保存设置（保守策略，可读日志确认）。
- 缓存预算 256 MiB 在普通文档上看不出差别；64 MiB 更省但回看会重渲染。
- MuPDF 64 MiB store 未显示收益，且未测大文档/图片密集型文档。
- Wine 下的内存数字不能等同于 Windows 原生。

## 9. 附录：文件索引

| 文件 | 作用 |
| --- | --- |
| `build-static.sh` | 设置 INCLUDE/LIB、库别名、调用 Ninja |
| `adapt-ninja.py` | 转换 Premake 生成的 Ninja 图 |
| `pack-static.py` | 打包字体/翻译/JS 为内嵌 PAK |
| `translations/` | 中文翻译快照与转换器 |
| `local/` | 全部本地源码副本与补丁 |
| `tree/` | 隔离构建视图（`.work` 中间产物、`out` 产物）|
| `README-zh.md` | 构建步骤与各功能说明 |
| `讲义-Linux交叉编译Windows程序.md` | 交叉编译原理、CMake 对比、XChange 分析 |
| `pdf-bookmarks/` | 内嵌的 PDF 书签脚本、批量清单、生成器与说明（见 §10）|
| 本文 | 架构、修改、编译的总览 |

## 10. 内嵌真正的 PDF 书签（资源层改造，不动 C++）

**Bookmark ≠ Favorite**：`Ctrl+B` 的 Favorites 只写 `SumatraPDF-settings.txt`；这里写的是 PDF 自身的 `/Outlines` 字典，F12 的 Bookmarks 侧栏与其他阅读器都能看到。

| 项 | 内容 |
| --- | --- |
| 依据 | 本 EXE 已静态链接 MuPDF 1.28.5 的 JS 运行器 `murun_main`（`src/SumatraPDF.cpp:16166, 16201`），`run` 与 `CmdRunPDFScript` 都可用；`Document.outlineIterator()` 支持 insert/delete，`doc.save()` 写回 PDF |
| 缺口 | 上游 `scripts.js` 来自私有 `sumatra-website` 仓库，本构建没有它，所以「Run PDF Script...」的 Example Scripts 原本是空的（见 `README-zh.md` 第 12 行）|
| 改动 | 新增 `pdf-bookmarks/` 三个 JS（单条书签 / 批量清单 / 只读列出），`make-scripts.py` 生成 `tree/.work/scripts.js`（10,967 字节，按 `// ---` 分割、`// Info:` 命名），`pack-static.py` 将其打进 `embedded-static.lzsa`；C++ 源码与 `local/` 补丁均未改 |
| 构建 | `python3 pdf-bookmarks/make-scripts.py` → `bash build-static.sh`；Ninja 只跑 3 步（重打资源包、编译 .res、重链），无需 Premake / `adapt-ninja.py` |
| 入口 | GUI：打开 PDF → `Ctrl+K` 搜 `Run PDF Script`（或右键 → Document → Run PDF Script...）→ Example Scripts → 选书签脚本 → 改脚本顶部 `CFG_*` 几行 → `Ctrl+Enter`；CLI：`SumatraPDF-static.exe run add-one-bookmark.js in.pdf out.pdf 42 "标题" append` |
| 为什么没有 `// Arg:` 参数行 | **Wine 6.0.2 下该对话框只要创建参数行就崩溃**（`EM_SETCUEBANNER` 路径，异常地址在 Wine 模块内），用**未改动的原 EXE** 点「Add argument」可稳定复现，属上游对话框在 Wine 下的既有缺陷，不是本次引入。故打包时默认剥掉 `// Arg:` 行，改由脚本顶部 CONFIG 块传参；`make-scripts.py --keep-arg-rows` 可恢复预填参数行（仅限真机 Windows）|
| 安全 | 输出恒为新文件，不覆盖输入；不触碰设置文件；签名 PDF 重写后签名失效 |
| 证据 | 200 页测试 PDF 写入 9 条（含 3 级嵌套），`dump` 页码全部正确；字节级校验目录含 `/Outlines`、9 个 `/Title` + 9 个 `/Dest`；`append` 模式 1→2 条、9→18 条；无参 CONFIG 路径与有参 CLI 路径都写出书签；`runtime-smoke.sh` PASS；资源包中 `scripts.js` 条目大小 10,967 / CRC32 与生成文件一致；GUI 实测对话框正常显示内嵌脚本且无崩溃（对照：含参数行版本必崩）|
| 已知差异 | Wine 6.0.2 CRT 不支持 MuPDF 新建输出用的 `fopen("wb+x")`（`ext/mupdf/source/fitz/output.c:392`），脚本自动回退 `incremental`；真机 Windows 11 走 `compress` 全量重写。真机 GUI 未取证 |
| 详细文档 | `pdf-bookmarks/README.md` |