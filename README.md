# Blink v2 — 原生极速 Windows 11 文件管理器

Pure **C++20 + Win32 + Direct2D 1.1 + DirectWrite + DirectComposition** native Windows 11 file manager. Zero third-party UI runtime (no WinUI 3, no WebView2, no Electron).

## 核心特性

- **极轻体积**：全套 4 个原生可执行文件总计 **< 2 MB**（便携 ZIP 包 **< 1 MB**），无外部运行库依赖。
- **Everything 级极速索引（`BLK6`）**：
  - 零反序列化内存映射加载（`MapViewOfFile`，20 万+ 文件冷加载 **~0.1 ms**）
  - 多核并行检索 + 中文拼音首字母匹配（`wjglq` 秒搜 `文件管理器`）+ `ext:` 后缀筛选 + 文件夹体积即时汇总
  - 内置极薄 `BlinkIndexService.exe`（支持 NTFS MFT 直扫与无管理员权限多线程自动降级）
  - 内置只读 AI Agent 接口 `blinkctl.exe`（CLI + 标准 JSON-RPC 2.0 `blinkctl mcp` 服务）
- **Win11 + Pulse 现代交互**：
  - 集成多标签页（拖拽换序、中键关闭）、一键左右双栏分屏（`F3` / `Ctrl+\`）、可自由拖动列宽与右侧留白
  - 实时外观工作台：`Mica / Mica Alt / Acrylic 毛玻璃 / 纯色透明玻璃`、毛玻璃强度（10%–100%）与不透明强度（10%–100%）、深浅模式、主题强调色、自定义壁纸 + GPU 高斯模糊、自定义文件夹颜色
  - 自研毫秒级弹出 Win11 风格右键菜单（含顶部快捷操作栏 + 按需唤出系统原生扩展菜单 `BlinkShellHost.exe`）
- **完整日常与远端闭环**：
  - 零过度防御：全面畅通 OneDrive、NTFS 符号链接/目录联接、网络映射盘、ISO、UNC、`\\wsl$`、无后缀与点文件（`.env`/`Makefile`）
  - 复制/剪切/粘贴/回收站/带确认永久删除/新建/原地重命名/撤销重做/批量重命名/右侧快速预览（图片/代码/压缩包直览与一键解压）
  - 远端存储：**WebDAV**（支持 HTTPS、可选局域网 HTTP、可选自签证书信任、安全 302 重定向、覆盖上传/下载）与 **SFTP**（支持自定义客户端路径、私钥/SSH Agent、`~` 路径、防参数注入）

## 常用快捷键

| 快捷键 | 功能 |
|---|---|
| `Ctrl+K` / `Ctrl+F` | 全盘秒搜（支持拼音 / `ext:`） / 当前目录筛选 |
| `Ctrl+L` | 编辑地址栏路径 |
| `Space` | 开关右侧快速预览面板（图片/代码/压缩包/元数据） |
| `F3` / `Ctrl+\` | 切换左右双栏分屏 |
| `Ctrl+T` / `Ctrl+W` / `Ctrl+Tab` | 新建 / 关闭 / 切换标签页 |
| `Ctrl+C` / `X` / `V` / `Z` / `Y` | 复制 / 剪切 / 粘贴 / 撤销 / 重做 |
| `F2` / `Ctrl+Shift+N` | 原地重命名 / 新建文件夹 |
| `Delete` / `Shift+Delete` | 安全移入回收站 / 带二次确认的永久删除 |
| `Alt+Enter` / 鼠标右键 | 系统属性 / Win11 风格右键菜单 |

## 编译与打包

```powershell
# 编译 Release
.\build.ps1 -Configuration Release

# 编译并生成便携 ZIP 包 (.build\v2\dist\Blink-v2.0.0-win64-portable.zip)
.\build.ps1 -Configuration Release -Package

# 运行真实自动化测试套
.\.build\v2\Release\bin\BlinkTests.exe
```

## AI 助手 MCP 只读秒查接入

```bash
blinkctl.exe status
blinkctl.exe find wjglq --json
blinkctl.exe tree-size D:\Work --top 10
blinkctl.exe mcp   # 标准 JSON-RPC 2.0 stdio MCP 服务
```
