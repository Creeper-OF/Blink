<p align="center">
  <img src="assets/blink_logo.png" width="128" alt="Blink Logo" />
</p>

# Blink v2

一个自己写来日常用的 Windows 原生文件管理器（纯 C++20 + Win32 + Direct2D + DirectComposition）。

**不需要装任何运行库、不带 Electron / WebView2 / FFmpeg**，单独拷一个 **`Blink.exe`（约 1.67 MB）** 到任意 Win10 (1809+) / Win11 64 位电脑上双击就能直接用。

---

## 主要做了哪些东西

### 1. 单个 exe 就能跑，不折腾系统
- **单文件便携**：静态链接了 CRT 和 `libssh2`（用系统自带 WinCNG 加密），不缺 DLL；Win10 经典右键菜单（`--shell-host`）和提权扫盘（`--index-build`）也直接集成在 `Blink.exe` 里，不需要带一堆辅助程序。
- **多窗口 + 单托盘**：可以同时开多个 Blink 窗口互相拖文件、复制粘贴，但任务栏右下角永远只留一个系统托盘图标；支持开机静默启动到托盘，点关闭按钮时首次会问你是直接退出还是常驻托盘。
- **可无痕还原的默认文件管理器**：开启「设为默认文件管理器」用的是 Windows 易失性内存注册表（`REG_OPTION_VOLATILE`），不想用了可以在左上角 Blink 菜单 / 托盘菜单一键关掉，哪怕直接把程序删了，重启电脑也会自动恢复系统自带的资源管理器。

### 2. 全盘快速搜索
- **和 Everything 相同的 NTFS MFT 直扫方案**：点建索引时可以一键提权读 NTFS 主文件表，100 万级文件一般 2～5 秒就能建完；如果不想给管理员权限，会自动走多线程 `FindFirstFileExW` 遍历（实测 115 万文件约 7.5 秒），并跳过 `WinSxS` 这类系统冗余目录。
- **拼音首字母搜索 & 后缀筛选**：索引文件直接用 `MapViewOfFile` 内存映射加载，支持多关键词、按后缀筛选（比如 `ext:mp4`）和中文拼音首字母匹配（输 `wjglq` 就能搜出 `文件管理器`）。

### 3. 外观与缩略图
- **原生 Win11 毛玻璃**：支持 Mica / Mica Alt / Acrylic 亚克力 / 纯色切换，毛玻璃强度、不透明度、深浅色、强调色都能实时调；也支持选一张自己喜欢的图片当背景壁纸（清晰度和透明度单独调）。
- **视频 & 图片缩略图**：网格视图和右侧预览窗格都支持显示视频画面缩略图和图片缩略图。本地和 OneDrive 已同步的图片走系统缩略图缓存 + WIC 解码（纯云端占位文件不会触发自动下载）；**WebDAV / SFTP 远端视频**通过本地 HTTP Range 代理配合 Windows 自带的 Media Foundation 只拉取关键帧出图，不用把整个视频下载下来，出过的图会缓存在本地磁盘，下次秒出。

### 4. 远端存储、局域网共享 & 剪贴板同步
- **远端存储（SFTP / WebDAV / SMB）**：内置原生 `libssh2` SFTP 客户端、WinHTTP WebDAV（局域网地址自动绕过代理）和 SMB 映射，支持目录离线缓存、拖拽上传下载、SFTP 首次连接指纹确认；播远端视频时，装了 WinFsp 会走虚拟流式挂载，没装则自动回退到本地 HTTP Range 代理直连播放器。
- **局域网文件共享**：内置 WebDAV + 网页浏览下载服务，独立加密账号密码，支持给单个文件生成临时下载直链（支持断点续传），也支持自动搜索同一局域网里开了共享的 Blink 设备一键连上。
- **局域网剪贴板同步**：同局域网多台电脑互传文字用，加了 SHA-256 内容去重、序列号和回环抑制，不会死循环刷屏。

---

## 常用快捷键

| 快捷键 | 说明 |
|---|---|
| `Ctrl+K` / `Ctrl+F` | 全盘搜索（支持拼音 / `ext:`）/ 当前目录筛选 |
| `Ctrl+L` | 编辑地址栏 |
| `Space` | 开关右侧预览窗格 |
| `F3` / `Ctrl+\` | 左右双栏分屏 |
| `Ctrl+T` / `Ctrl+W` / `Ctrl+Tab` | 新建 / 关闭 / 切换标签页 |
| `Ctrl+C` / `X` / `V` / `Z` / `Y` | 复制 / 剪切 / 粘贴 / 撤销 / 重做 |
| `F2` / `Ctrl+Shift+N` | 重命名（多选自动批量重命名）/ 新建文件夹 |
| `Delete` / `Shift+Delete` | 移入回收站 / 确认后永久删除 |
| `Alt+Enter` | 打开属性面板 |

---

## 自己编译

需要 Windows 10/11 (x64)、MSVC Build Tools 2022（C++20）、CMake 3.24+ 和 Ninja：

```powershell
# 编译 Release 并生成便携包 (.build\v2\dist\Blink-v2.0.0-win64-portable.zip)
.\build.ps1 -Configuration Release -Package

# 运行集成测试 (47/47)
.\.build\v2\Release\bin\BlinkTests.exe
```

---

## 作者

- **网名**：CreeperOF / OFEOFAGF
- **QQ**：`3477349297`
- **Bilibili**：https://space.bilibili.com/326214
