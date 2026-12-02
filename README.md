# Blink v2 文件管理器

Blink v2 是面向 Windows 11 的极速、极小体积、高颜值原生文件管理器：
- **极速渲染**：纯 C++20 + Win32 + Direct2D 1.1 + DirectWrite + DirectComposition（120Hz GPU 动效、原生 Mica / Mica Alt / Acrylic 毛玻璃与自定义主题/文件夹图标）。
- **Everything 级搜索**：`BLK6` 内存映射扁平索引 + 多核 AVX2/SIMD 分片扫描 + 目录体积秒级聚合，无服务时自动降级多线程目录直搜。
- **实用优先，拒绝过度防御**：原生支持 OneDrive、符号链接/联接、网络映射盘、挂载 ISO、UNC、`\\wsl$`、无后缀/`.env` 文件、局域网 HTTP/自签 WebDAV 与 SFTP 密码+密钥登录。
- **AI Agent 友好**：内置极轻量只读状态查询接口 `blinkctl`，毫秒级返回目录增量变更与检索结果。

## 快速构建与启动

工具链：本机 `D:\DEV\C++\BuildTools2022`（MSVC v143 / CMake / Ninja）+ Windows SDK `10.0.26100.0`，**零第三方 UI 运行库依赖**。

```powershell
# 构建 Release（输出到 .build\v2\Release\Blink.exe）
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release

# 构建并直接启动
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release -Run
```

## 目录结构

- `src/Blink.Core/`：三级优先级多核线程池、主题与美化模型、`BLK6` 扁平索引底座
- `src/Blink.UI/`：Win32 无边框窗口、DWM 材质（Mica/Acrylic）、Direct2D/DirectWrite/DirectComposition 渲染与动效引擎
- `src/Blink.App/`：主程序入口与界面装配
- `src/Blink.FileOps/`：本地文件操作、撤销历史、剪贴板与拖放（M3）
- `src/Blink.Remote/`：SFTP 与 WebDAV 远端存储（M4）
- `src/Blink.IndexService/`：极薄 NTFS MFT+USN 常驻服务（M2）
- `src/Blink.ShellHost/`：第三方 Shell 右键扩展隔离宿主（M3）
- `src/Blink.AgentCtl/`：Agent 只读文件状态查询接口 `blinkctl`（M2）
- `tests/`：轻量真实单元测试（零源码 grep 假测试）
