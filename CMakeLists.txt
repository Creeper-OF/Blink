cmake_minimum_required(VERSION 3.24)
project(BlinkV2 VERSION 2.9.22 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(
        /utf-8
        /MP
        $<$<COMPILE_LANGUAGE:CXX>:/W4>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
    )
    add_compile_definitions(
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A00000C
        BLINK_VERSION_WSTR=L"${PROJECT_VERSION}"
    )
    # Use static CRT in Release for a 100% standalone single-file exe
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options($<$<CONFIG:Release>:/O2> $<$<CONFIG:Release>:/GL> $<$<CONFIG:Release>:/Gw> $<$<CONFIG:Release>:/Gy>)
    add_link_options($<$<CONFIG:Release>:/LTCG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# ---------------------------------------------------------------------------
# Third-Party: Static libssh2 with Windows native WinCNG (Zero OpenSSL!)
# ---------------------------------------------------------------------------
set(CRYPTO_BACKEND "WinCNG" CACHE STRING "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_ZLIB_COMPRESSION OFF CACHE BOOL "" FORCE)
set(LIBSSH2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)

set(BLINK_LIBSSH2_LOCAL "${CMAKE_CURRENT_SOURCE_DIR}/.build/v2/deps/libssh2")
if(EXISTS "${BLINK_LIBSSH2_LOCAL}/CMakeLists.txt")
    add_subdirectory("${BLINK_LIBSSH2_LOCAL}" "${CMAKE_CURRENT_BINARY_DIR}/deps/libssh2" EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    FetchContent_Declare(
        libssh2
        GIT_REPOSITORY https://github.com/libssh2/libssh2.git
        GIT_TAG libssh2-1.11.1
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(libssh2)
endif()

# ---------------------------------------------------------------------------
# Blink.Core (multi-core thread pool, theme model, BLK6 index, grouping, folder sizes)
# ---------------------------------------------------------------------------
add_library(Blink.Core STATIC
    src/Blink.Core/src/ThreadPool.cpp
    src/Blink.Core/src/Theme.cpp
    src/Blink.Core/src/FileBrowser.cpp
    src/Blink.Core/src/FileGrouping.cpp
    src/Blink.Core/src/FolderSizeScanner.cpp
    src/Blink.Core/src/SidebarTree.cpp
    src/Blink.Core/src/Settings.cpp
    src/Blink.Core/src/Pinyin.cpp
    src/Blink.Core/src/BlkIndex.cpp
    src/Blink.Core/src/BlkBuilder.cpp
    src/Blink.Core/src/DirWatcher.cpp
    src/Blink.Core/src/Logger.cpp
)
target_include_directories(Blink.Core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.Core/include
)
target_link_libraries(Blink.Core PUBLIC dwmapi)

# ---------------------------------------------------------------------------
# Blink.UI (Win32 + D3D11 + Direct2D 1.1 + DirectWrite + DirectComposition)
# ---------------------------------------------------------------------------
add_library(Blink.UI STATIC
    src/Blink.UI/src/DCompHost.cpp
    src/Blink.UI/src/Animation.cpp
    src/Blink.UI/src/IconPainter.cpp
    src/Blink.UI/src/ThumbnailCache.cpp
    src/Blink.UI/src/RemoteThumbnailDecoder.cpp
    src/Blink.UI/src/GlassTextInput.cpp
    src/Blink.UI/src/AnimatedWallpaper.cpp
)
target_include_directories(Blink.UI PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.UI/include
)
target_link_libraries(Blink.UI PUBLIC
    Blink.Core
    d3d11
    dxgi
    d2d1
    dxguid
    dwrite
    dcomp
    dwmapi
    uxtheme
    windowscodecs
    ole32
    shell32
    shlwapi
    user32
    gdi32
    mfplat
    mfreadwrite
    mfuuid
    winmm
)

# ---------------------------------------------------------------------------
# Blink.FileOps (Native Copy/Move/Recycle/Rename/Clipboard/Undo/Archive)
# ---------------------------------------------------------------------------
add_library(Blink.FileOps STATIC
    src/Blink.FileOps/src/FileOps.cpp
    src/Blink.FileOps/src/BatchAndArchive.cpp
    src/Blink.FileOps/src/ShellSelectBridge.cpp
    src/Blink.FileOps/src/ShellLauncher.cpp
    src/Blink.FileOps/src/RecycleBinOps.cpp
    src/Blink.FileOps/src/ShellNewTemplates.cpp
)
target_include_directories(Blink.FileOps PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.FileOps/include
)
target_link_libraries(Blink.FileOps PUBLIC Blink.Core shell32 ole32 oleaut32 shlwapi user32 advapi32 gdi32)

# ---------------------------------------------------------------------------
# Blink.Remote (WebDAV WinHTTP + Native Persistent libssh2 SFTP + SMB + Disk Cache)
# ---------------------------------------------------------------------------
add_library(Blink.Remote STATIC
    src/Blink.Remote/src/WebDavClient.cpp
    src/Blink.Remote/src/SftpClient.cpp
    src/Blink.Remote/src/RemoteCache.cpp
    src/Blink.Remote/src/RemoteSavedStore.cpp
    src/Blink.Remote/src/RemoteEditSync.cpp
    src/Blink.Remote/src/RemoteStreamProxy.cpp
    src/Blink.Remote/src/WinFspMount.cpp
    src/Blink.Remote/src/ShareConfig.cpp
    src/Blink.Remote/src/ShareServer.cpp
    src/Blink.Remote/src/FtpServer.cpp
    src/Blink.Remote/src/SftpServer.cpp
    src/Blink.Remote/src/LanDiscovery.cpp
    src/Blink.Remote/src/ClipboardSync.cpp
)
target_include_directories(Blink.Remote PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.Remote/include
)
target_include_directories(Blink.Remote PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/.build/v2/deps/winfsp/inc
)
target_link_libraries(Blink.Remote PUBLIC
    Blink.Core
    libssh2_static
    winhttp
    ws2_32
    iphlpapi
    bcrypt
    crypt32
    windowscodecs
    shell32
    ole32
    oleaut32
    mfplat
    mfreadwrite
    mfuuid
    user32
    gdi32
    advapi32
    mpr
)

# ---------------------------------------------------------------------------
# Blink.Agent (RFC 8259 JSON-RPC 2.0 / MCP dual-framing server + CLI + GUI IPC)
# ---------------------------------------------------------------------------
add_library(Blink.Agent STATIC
    src/Blink.Agent/src/AgentBridge.cpp
)
target_include_directories(Blink.Agent PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.Agent/include
)
target_link_libraries(Blink.Agent PUBLIC
    Blink.Core
    Blink.Remote
    bcrypt
    shell32
    ole32
    user32
)

# ---------------------------------------------------------------------------
# Blink.QuickSearch (Wox-inspired pure native C++20/D2D1/DComp instant launcher)
# ---------------------------------------------------------------------------
add_library(Blink.QuickSearch STATIC
    src/Blink.QuickSearch/src/AppIndexer.cpp
    src/Blink.QuickSearch/src/QuickSearchBar.cpp
)
target_include_directories(Blink.QuickSearch PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.QuickSearch/include
)
target_link_libraries(Blink.QuickSearch PUBLIC Blink.UI Blink.Core userenv shell32 ole32 user32 advapi32 dwmapi)

# ---------------------------------------------------------------------------
# Blink.App (Main desktop executable)
# ---------------------------------------------------------------------------
add_executable(Blink WIN32
    src/Blink.App/src/main.cpp
    src/Blink.App/src/EmbeddedModes.cpp
    src/Blink.App/src/FilePane.cpp
    src/Blink.App/src/PreviewPane.cpp
    src/Blink.App/src/ContextMenu.cpp
    src/Blink.App/src/ShellMenuBridge.cpp
    src/Blink.App/src/RemoteDialog.cpp
    src/Blink.App/src/RemoteManagerDialog.cpp
    src/Blink.App/src/Updater.cpp
    src/Blink.App/src/FolderPickerDialog.cpp
    src/Blink.App/src/ShareManagerDialog.cpp
    src/Blink.App/src/SettingsDialog.cpp
    src/Blink.App/src/PropertiesDialog.cpp
    src/Blink.App/src/BatchRenameDialog.cpp
    src/Blink.App/src/ConflictDialog.cpp
    src/Blink.App/src/DragDrop.cpp
    src/Blink.App/src/BlinkWindow.cpp
    src/Blink.App/src/BlinkNavigation.cpp
    src/Blink.App/src/BlinkFileActions.cpp
    src/Blink.App/src/BlinkRenderer.cpp
    src/Blink.App/src/BlinkPaneRenderer.cpp
    src/Blink.App/src/Blink.manifest
    src/Blink.App/src/Blink.rc
)
target_include_directories(Blink PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.App/src
)
target_link_libraries(Blink PRIVATE Blink.UI Blink.Core Blink.FileOps Blink.Remote Blink.Agent Blink.QuickSearch psapi comdlg32 advapi32 winhttp bcrypt delayimp)
if(MSVC)
    target_link_options(Blink PRIVATE
        /DELAYLOAD:d3d11.dll
        /DELAYLOAD:dxgi.dll
        /DELAYLOAD:d2d1.dll
        /DELAYLOAD:dcomp.dll
        /DELAYLOAD:dwrite.dll
        /DELAYLOAD:windowscodecs.dll
        /DELAYLOAD:winhttp.dll
        /DELAYLOAD:dwmapi.dll
        /DELAYLOAD:comdlg32.dll
        /DELAYLOAD:crypt32.dll
        /DELAYLOAD:ws2_32.dll
        /DELAYLOAD:mpr.dll
        /DELAYLOAD:uxtheme.dll
        /DELAYLOAD:ole32.dll
        /DELAYLOAD:oleaut32.dll
        /DELAYLOAD:bcrypt.dll
        /DELAYLOAD:psapi.dll
        /DELAYLOAD:mfplat.dll
        /DELAYLOAD:mfreadwrite.dll
        /DELAYLOAD:winmm.dll
        /DELAYLOAD:iphlpapi.dll
        /DELAYLOAD:userenv.dll
        /DELAYLOAD:shlwapi.dll
    )
endif()
set_target_properties(Blink PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# BlinkIndexService (Ultra-thin NTFS MFT + USN resident index service)
# ---------------------------------------------------------------------------
add_executable(BlinkIndexService
    src/Blink.IndexService/src/main.cpp
)
target_link_libraries(BlinkIndexService PRIVATE Blink.Core advapi32 shell32 ole32)
set_target_properties(BlinkIndexService PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# blinkctl (Sub-millisecond read-only CLI + MCP bridge for AI Agents)
# ---------------------------------------------------------------------------
add_executable(blinkctl
    src/Blink.AgentCtl/src/main.cpp
)
target_link_libraries(blinkctl PRIVATE Blink.Agent Blink.Remote Blink.Core bcrypt shell32 ole32 user32)
set_target_properties(blinkctl PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# BlinkShellHost (Isolated native Shell IContextMenu + Properties host)
# ---------------------------------------------------------------------------
add_executable(BlinkShellHost WIN32
    src/Blink.ShellHost/src/main.cpp
)
target_link_libraries(BlinkShellHost PRIVATE shell32 ole32 user32)
set_target_properties(BlinkShellHost PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# BlinkSearch (Standalone single-file Wox-inspired quick launcher)
# ---------------------------------------------------------------------------
add_executable(BlinkRay WIN32
    src/Blink.QuickSearchApp/src/main.cpp
    src/Blink.App/src/Blink.manifest
    src/Blink.QuickSearchApp/src/BlinkSearch.rc
)
target_link_libraries(BlinkRay PRIVATE Blink.QuickSearch Blink.UI Blink.Core shell32 ole32 user32 advapi32 userenv)
set_target_properties(BlinkRay PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# BlinkTests (Real runtime unit & integration test suite, zero grep fakes)
# ---------------------------------------------------------------------------
add_executable(BlinkTests
    tests/BlinkTests.cpp
    src/Blink.App/src/DragDrop.cpp
    src/Blink.App/src/ContextMenu.cpp
    src/Blink.App/src/FilePane.cpp
    src/Blink.App/src/Updater.cpp
)
target_include_directories(BlinkTests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Blink.App/src
)
target_link_libraries(BlinkTests PRIVATE Blink.UI Blink.Core Blink.FileOps Blink.Remote Blink.Agent winhttp bcrypt ole32 shell32 shlwapi dwmapi advapi32)
set_target_properties(BlinkTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
