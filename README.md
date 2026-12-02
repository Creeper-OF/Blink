# Blink v2 — 极速原生 Windows 11 文件管理器

> **Pure C++20 + Win32 + Direct2D 1.1 + DirectWrite + DirectComposition**  
> 零第三方 UI 运行时（无 WinUI 3 / 无 WebView2 / 无 Electron）· 全套 4 程序仅 **1.62 MB** · 便携压缩包 **803 KB**

Blink v2 是一款面向 Windows 11 从零重构的原生极速文件管理器，融合 **Everything 级别的本地秒搜速度**、**Windows 11 资源管理器 + Pulse 的清爽现代交互**，以及**无过度防御拦截的日常文件管理体验**。

*A ground-up native Windows 11 file manager built in pure C++20, Win32, Direct2D 1.1, and DirectComposition. Zero third-party UI runtime overhead, Everything-class sub-millisecond indexed search, and full everyday usability without paranoid filesystem blocks.*

---

## 核心特性 · Key Features

### 1. 极致轻量与原生性能 · Ultra-Lightweight Native Core
- **体量极小**：`Blink.exe`（715 KB）+ `BlinkIndexService.exe`（326 KB）+ `blinkctl.exe`（413 KB）+ `BlinkShellHost.exe`（210 KB）全套合计 **1.62 MB**，零外部 DLL/运行库依赖。
- **GPU 硬件加速渲染**：基于 Direct3D 11 + Direct2D 1.1 + DirectComposition，120Hz 临界阻尼弹簧动效；24,581 项真实目录（`C:\Windows\WinSxS`）虚拟列表单帧渲染 **~5.3 ms**。
- **3 通道多核线程池**：实时搜索/目录列表、后台缩略图与体积汇总、重型 I/O 互不阻塞。

### 2. Everything 级极速搜索引擎（`BLK6`）· Instant Search Engine
- **零反序列化内存映射**：自定义扁平二进制索引 `BLK6`（`MapViewOfFile` 直接映射），208,999 个真实文件冷加载仅 **~0.11 ms**。
- **多核并行 + 中文拼音首字母秒搜**：支持多关键词、后缀筛选（如 `ext:cpp theme`）与内置零词库中文拼音首字母检索（输入 `wjglq` 即可在 **~2.7 ms** 内命中 `文件管理器`）。
- **文件夹体积即时汇总**：建索引时单遍自底向上汇总所有子目录体积。
- **双模式扫描**：安装 `BlinkIndexService.exe` 时直读 NTFS MFT + USN；无管理员权限时自动降级为多核并行目录扫描，开箱即用。
- **AI 编程助手只读接口（`blinkctl.exe` + MCP）**：提供 `status` / `find` / `tree-size` / `stat` 命令行与标准 JSON-RPC 2.0 `blinkctl mcp` 服务，让 AI 助手毫秒级掌握项目文件状态。

### 3. 现代 Win11 + Pulse 视觉与交互 · Modern Fluent UI
- **多标签页 + 一键左右双栏分屏（`F3` / `Ctrl+\`）**：支持标签拖拽换序、中键关闭、同标签内左右独立浏览。
- **自由可调列宽 + 右侧/底部留白**：详细视图支持鼠标拖动表头分隔线自由调整列宽，右侧与底部保留原生风格空白区，随时右键新建文件或粘贴。
- **自研 Win11 原生复刻右键菜单**：Direct2D 毫秒弹出、零 DPI 错位，顶部集成「剪切 / 复制 / 重命名 / 删除」快捷栏，支持新建、复制路径、一键解压、打开终端，并可按需呼出隔离的系统原生扩展菜单（`BlinkShellHost.exe`）。
- **外观与个性化工作台**：
  - 实时切换 **Mica / Mica Alt / Acrylic 毛玻璃 / 纯色透明玻璃**（失焦自动保活，仅在全屏/最大化窗口覆盖时切换不透明）
  - 独立可拖动滑杆：**毛玻璃强度（10%–100%）**、**不透明强度（10%–100%）**
  - **自定义背景壁纸**：独立 **壁纸清晰度（0%–100%，默认 100% 原图无模糊）** 与 **壁纸不透明度（10%–100%）** 滑杆
  - 深色 / 浅色 / 跟随系统、多款主题强调色、3 档动效预设、**自定义选中文件夹颜色**

### 4. 日常与远端完整闭环 · Everyday & Remote Storage
- **零过度防御拦截**：原生畅通 **OneDrive 云盘**（预览严格跳过云端占位文件，不偷跑流量）、**NTFS 符号链接 / 目录联接**、**网络映射盘**、**光驱/ISO**、**UNC**、**`\\wsl$`**，以及 `.env` / `.gitignore` / `Makefile` / `README` 等点文件与无后缀文件。
- **文件操作闭环**：复制 / 剪切 / 粘贴（完全兼容系统及第三方剪贴板工具）、安全移入回收站（绝不静默永久删除）、带二次确认的永久删除、原地重命名（`F2`）、撤销/重做（`Ctrl+Z` / `Ctrl+Y`）、批量重命名、右侧快速预览（`Space` 看图/代码/元数据）及 **ZIP / 7z / RAR / TAR / GZ / ZST** 直览与一键解压。
- **远端存储（WebDAV & SFTP）**：
  - **WebDAV**：支持 HTTPS、**可选局域网 HTTP**（家用 NAS / Alist 友好）、**可选自签证书信任**、安全 302 重定向（防 HTTPS 降级且不跨站泄漏凭据）、支持覆盖上传/下载。
  - **SFTP**：支持自定义 OpenSSH 客户端路径、SSH Agent / 私钥、`~` 路径，具备严格 SSH 参数注入防护。

---

## 常用快捷键 · Keyboard Shortcuts

| 快捷键 | 功能 | Action |
|---|---|---|
| `Ctrl+K` / `Ctrl+F` | 全盘秒搜（支持拼音 / `ext:`）/ 当前目录筛选 | Global instant search / Local filter |
| `Ctrl+L` | 编辑地址栏路径 | Focus address bar |
| `Space` | 开关右侧快速预览面板 | Toggle Quick Look preview pane |
| `F3` / `Ctrl+\` | 切换左右双栏分屏 | Toggle dual-pane split view |
| `Ctrl+T` / `Ctrl+W` / `Ctrl+Tab` | 新建 / 关闭 / 切换标签页 | New / Close / Cycle tabs |
| `Ctrl+C` / `X` / `V` / `Z` / `Y` | 复制 / 剪切 / 粘贴 / 撤销 / 重做 | Copy / Cut / Paste / Undo / Redo |
| `F2` / `Ctrl+Shift+N` | 原地重命名 / 新建文件夹 | Rename / New folder |
| `Delete` / `Shift+Delete` | 移入回收站 / 二次确认永久删除 | Recycle Bin / Confirmed permanent delete |
| `Alt+Enter` / 鼠标右键 | 系统属性 / Win11 风格右键菜单 | Properties / Fluent context menu |

---

## 编译、打包与测试 · Build, Package & Test

需要 Windows 10/11 (x64)、MSVC Build Tools 2022（C++20）、CMake 3.24+ 与 Ninja：

```powershell
# 编译 Release
.\build.ps1 -Configuration Release

# 编译并生成便携 ZIP 包 (.build\v2\dist\Blink-v2.0.0-win64-portable.zip)
.\build.ps1 -Configuration Release -Package

# 运行本地真实集成测试套 (24/24)
.\.build\v2\Release\bin\BlinkTests.exe

# 运行本地实时 WebDAV 联调测试 (6/6)
python3 tests/webdav_live_test.py
```

## AI Agent 只读秒查（CLI & MCP）

```bash
blinkctl.exe status
blinkctl.exe find wjglq --json
blinkctl.exe find ext:cpp theme --limit 20
blinkctl.exe tree-size D:\Work --top 10
blinkctl.exe mcp   # 标准 JSON-RPC 2.0 stdio MCP 服务
```

---

## 许可证 · License

[MIT License](./LICENSE)

---

操你妈gpt毁了我的代码
