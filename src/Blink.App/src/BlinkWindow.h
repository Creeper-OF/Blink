#pragma once

#include "ContextMenu.h"
#include "DragDrop.h"
#include "FilePane.h"
#include "PreviewPane.h"
#include "Updater.h"
#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/FileGrouping.h"
#include "Blink/Core/FolderSizeScanner.h"
#include "Blink/Core/Settings.h"
#include "Blink/Core/SidebarTree.h"
#include "Blink/Core/Theme.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/FileOps/FileOps.h"
#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/FileOps/ShellSelectBridge.h"
#include "Blink/FileOps/ShellLauncher.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/Remote/ShareServer.h"
#include "Blink/Remote/ClipboardSync.h"
#include "Blink/UI/Animation.h"
#include "Blink/QuickSearch/QuickSearchBar.h"
#include "Blink/UI/AnimatedWallpaper.h"
#include "Blink/UI/DCompHost.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>

namespace blink::app {

enum class HitKind : uint8_t {
    None = 0,
    CaptionMin,
    CaptionMax,
    CaptionClose,
    TabSelect,
    TabClose,
    TabAdd,
    NavBack,
    NavForward,
    NavUp,
    NavRefresh,
    CrumbClick,
    AddressEdit,
    FilterEdit,
    FilterClear,
    GlobalSearchToggle,
    IndexRebuildClick,
    ViewModeToggle,
    SortModeToggle,
    SplitToggle,
    CompareToggle,
    CommandPaletteItem,
    PreviewToggle,
    HiddenToggle,
    ThemeDrawerToggle,
    PreviewOpenBtn,
    PreviewRenameBtn,
    PreviewExtractBtn,
    PreviewPropsBtn,
    SidebarPlace,
    SidebarDrive,
    SidebarPinAdd,
    SidebarPinnedItem,
    SidebarPinnedRemove,
    SidebarRemoteAdd,
    SidebarRemoteItem,
    SidebarRemoteRemove,
    SidebarTreeToggle,
    SidebarTreeItem,
    SidebarResizeGrip,
    HomeDriveCard,
    HomePlaceCard,
    HomeRemoteCard,
    PaneActivate,
    ColHeaderBar,
    SortHeader,
    ColResizeGrip,
    GroupHeaderToggle,
    GroupHeaderSelect,
    FileItem,
    // Theme drawer controls
    DrawerBackdrop,
    DrawerGlassSlider,
    DrawerOpacitySlider,
    DrawerColorMode,
    DrawerAccent,
    DrawerAnim,
    DrawerWallpaperPick,
    DrawerWallpaperClear,
    DrawerVideoSettingsToggle,
    DrawerVideoAudioToggle,
    DrawerVideoPauseMode,
    DrawerWallpaperFpsSlider,
    DrawerWallpaperClaritySlider,
    DrawerWallpaperOpacitySlider,
    DrawerFolderColor,
    DrawerFolderPreviewToggle,
    DrawerGlobalIconOverrideToggle,
    DrawerGlobalFolderIconPick,
    DrawerGlobalFolderIconClear,
    DrawerGlobalFolderFrontPick,
    DrawerGlobalFolderFrontClear,
    DrawerGlobalFileIconPick,
    DrawerGlobalFileIconClear,
    DrawerLocateBadgePick,
    DrawerLocateBadgeClear,
    DrawerDefaultFmToggle,
    TransferCancelBtn,
    SidebarShareManager,
    SidebarLanScan,
    SidebarLanPeer,
    BrandLogo
};

struct HitTarget {
    ui::RectF rect;
    HitKind kind = HitKind::None;
    int param = 0;
    int param2 = 0; // pane index or secondary id
};

enum class EditOverlayMode : uint8_t {
    None = 0,
    AddressBar,
    FilterBox,
    RenameBox,
    RemoteNewFolderBox,
    RemoteNewTextFileBox,
    CommandPalette
};

struct StartupOptions {
    int64_t start_qpc = 0;
    int64_t qpc_freq = 1;
    bool measure_startup = false;
    bool start_minimized = false;
    bool is_primary_instance = true;
    bool is_inprocess_child = false;
    std::wstring measure_out_path;
    std::wstring bench_dir;
    std::wstring initial_path;
    std::wstring initial_search;
    std::wstring initial_select;
    bool has_initial_pos = false;
    int initial_x = CW_USEDEFAULT;
    int initial_y = CW_USEDEFAULT;
    int initial_remote_idx = -1;
    std::wstring initial_remote_dir;
    bool has_initial_view_mode = false;
    core::ViewMode initial_view_mode = core::ViewMode::Details;
    // Zero-I/O shared state for instant in-process child windows
    bool has_shared_state = false;
    core::AppSettings shared_settings;
    std::vector<remote::RemoteProfile> shared_remotes;
    remote::ShareConfig shared_share_cfg;
    bool shared_is_default_fm = false;
    ui::ComPtr<ID2D1Bitmap1> shared_wallpaper_bmp;
    ui::ComPtr<ID2D1Bitmap1> shared_logo_bmp;
    ui::ComPtr<ID2D1Bitmap1> shared_locate_badge_bmp;
    std::vector<core::DriveInfo> shared_drives;
    std::vector<core::KnownPlace> shared_places;
    bool start_as_spare = false;
};

struct PendingExternalRequest {
    uint32_t kind = 0;
    std::wstring arg;
};

struct ClosedTabEntry {
    std::wstring path;
    int remote_idx = -1;
    std::wstring remote_dir;
    core::ViewMode view_mode = core::ViewMode::Details;
};

struct AsyncListingResult {
    int tab_idx = 0;
    int pane_idx = 0;
    uint64_t generation = 0;
    core::DirectoryListing listing;
    bool is_recycle_bin = false;
    std::vector<ops::RecycleBinItem> recycle_items;
};

struct RemoteTransferItem {
    std::wstring name;
    std::wstring remote_path;
    bool is_directory = false;
    uint64_t size_bytes = 0;
    uint64_t modified_ft = 0;
};

enum class RemoteMutationKind : uint8_t {
    RemovePaths = 0,
    RenamePath,
    AddFolder,
    AddFile
};

struct RemotePaneMutation {
    RemoteMutationKind kind = RemoteMutationKind::RemovePaths;
    int remote_idx = -1;
    std::wstring remote_dir;
    std::vector<std::wstring> removed_paths;
    std::wstring old_path;
    std::wstring new_path;
    std::wstring new_name;
    std::wstring toast;
    uint64_t new_size_bytes = 0;
    bool highlight_new_item = false;
};

struct RemoteClipboardState {
    bool active = false;
    bool is_cut = false;
    int remote_idx = -1;
    remote::RemoteProfile profile;
    std::vector<RemoteTransferItem> items;
    DWORD clipboard_seq = 0;
};

struct RecycleClipboardState {
    bool active = false;
    bool is_cut = false;
    std::vector<ops::RecycleBinItem> items;
    DWORD clipboard_seq = 0;
};

struct SidebarToggleTarget {
    std::wstring scope_id;
    std::wstring node_key;
    std::wstring path;
    int remote_idx = -1;
};

struct SidebarTreeLoadResult {
    std::wstring node_key;
    uint64_t generation = 0;
    std::vector<core::SubdirEntry> children;
};

struct FolderSizeBatchResult {
    int tab_idx = 0;
    int pane_idx = 0;
    uint64_t generation = 0;
    std::wstring parent_dir;
    std::vector<std::pair<std::wstring, uint64_t>> sizes;
};

struct PendingShellLaunch {
    std::wstring file_path;
    std::wstring working_dir;
    bool force_runas = false;
};

class BlinkWindow final {
public:
    explicit BlinkWindow(StartupOptions opts);
    ~BlinkWindow();

    bool Create(HINSTANCE instance, int cmd_show);
    int RunMessageLoop();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK StaticEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);

    LRESULT OnNcCalcSize(WPARAM wp, LPARAM lp);
    LRESULT OnNcHitTest(POINT screen_pt);
    void OnSize(uint32_t width_px, uint32_t height_px);
    void OnMouseMove(float x_dip, float y_dip);
    void OnMouseLeave();
    void OnLButtonDown(float x_dip, float y_dip);
    void OnLButtonUp(float x_dip, float y_dip);
    void OnLButtonDblClk(float x_dip, float y_dip);
    void OnRButtonUp(float x_dip, float y_dip);
    void OnMButtonUp(float x_dip, float y_dip);
    void OnMouseWheel(int delta, float x_dip, float y_dip);
    void OnKeyDown(WPARAM vk);
    void OnTimer(UINT_PTR timer_id);

    // Inline Win32 Edit overlay for Address Bar (Ctrl+L) and Instant Filter (Ctrl+F)
    void BeginEditOverlay(EditOverlayMode mode);
    void CommitEditOverlay(bool apply);

    // Navigation & async I/O (BlinkNavigation.cpp)
    void NavigatePane(int tab_idx, int pane_idx, const std::wstring& raw_path, bool push_history = true);
    void GoBack();
    void GoForward();
    void GoUp();
    void RefreshActivePane();
    void RefreshAllLocalAndRecyclePanes();
    void SetSplitPaneEnabled(bool enable);
    void ActivateVisibleItem(int pane_idx, int vis_idx, bool force_runas = false);
    void RequestLaunchLocalFile(const std::wstring& raw_file_path,
                                const std::wstring& raw_work_dir,
                                bool force_runas = false);
    void DrainDeferredShellLaunches();
    void DrainListingResults();
    void SchedulePaneFolderSizes(int tab_idx, int pane_idx);
    void CancelAllFolderSizeJobs();
    void DrainFolderSizeResults();
    void ApplyRemoteMutations();
    static void BroadcastRemoteEditSyncEvent(const remote::RemoteEditSyncEvent& ev);
    void LoadIndexAsync();
    void RebuildIndexAsync();
    void RunGlobalSearch(const std::wstring& query);
    bool IsPaneRemote(const FilePane& pane) const noexcept {
        return pane.remote_idx >= 0 && pane.remote_idx < static_cast<int>(remotes_.size());
    }
    bool IsActivePaneRemote() const noexcept {
        if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return false;
        return IsPaneRemote(tabs_[static_cast<size_t>(active_tab_)].Active());
    }
    void ClearRemoteProfileReferences(int removed_idx);
    void AddRemoteConnection();
    void PinActiveLocationToFavorites();
    void OpenPinnedFavorite(int pin_idx, int tab_idx, int pane_idx);
    std::vector<std::pair<std::wstring, bool>> BuildSidebarPlaceToggles() const;
    void ToggleSidebarTreeTarget(const SidebarToggleTarget& tgt, bool force_reload = false);
    void DispatchSidebarTreeLoad(const std::wstring& node_key, const std::wstring& path, int remote_idx, uint64_t gen);
    void DrainSidebarTreeResults();
    void RefreshExpandedSidebarNodesForLocalDir(const std::wstring& local_dir);
    void RefreshExpandedSidebarNodesForRemoteDir(int remote_idx, const std::wstring& remote_dir);
    void RefreshAllExpandedSidebarNodes();
    void BrowseRemoteProfile(int remote_idx, const std::wstring& remote_dir);
    void BrowseRemoteProfileInPane(int tab_idx, int pane_idx, int remote_idx, const std::wstring& remote_dir, bool push_history = true);
    void RequestRemoteAuthPrompt(int remote_idx, int tab_idx, int pane_idx,
                                 const std::wstring& remote_dir, const std::wstring& reason);
    std::vector<RemoteTransferItem> SelectedRemoteItemsOfPane(const FilePane& pane) const;
    void DownloadRemoteItem(int remote_idx, const std::wstring& remote_path, const std::wstring& file_name,
                            uint64_t known_size = 0, uint64_t known_modified_ft = 0);
    void MarkRemoteFileSavedInOpenPanes(int remote_idx, const std::wstring& remote_path);
    void DownloadSelectedRemoteItemTo();
    void PickAndUploadRemoteFiles();
    void UploadLocalFilesToRemote(std::vector<std::wstring> local_files, std::wstring target_remote_dir,
                                  int target_remote_idx = -1, bool delete_source_after = false);
    void StartRemoteToLocalTransfer(const remote::RemoteProfile& prof, std::vector<RemoteTransferItem> items,
                                    std::wstring local_dest_dir, bool delete_source_after);
    void StartRemoteToRemoteTransfer(const remote::RemoteProfile& src_prof, std::vector<RemoteTransferItem> items,
                                     const remote::RemoteProfile& dst_prof, std::wstring dst_remote_dir, bool is_move);
    void CommitRemoteNewFolder(const std::wstring& folder_name);
    void CommitRemoteNewTextFile(const std::wstring& file_name);
    void DeleteSelectedRemoteItem();
    void QueryDrivesAsync();
    void ApplyCustomHomeOrdersLocked();
    void ApplyCustomRemoteOrder();
    void CommitHomeCardReorder(int group, int src_slot, int dst_slot);
    void CheckForUpdatesAsync(bool manual);
    void PromptInstallUpdate(const UpdateCheckResult& info);
    bool WriteWorkspaceSnapshotJson(const std::wstring& dst_path) const;
    bool PromptCreateDesktopShortcutAndRelocate();
    void PickWallpaperFile();
    void ReloadWallpaperBitmap();
    void ReloadLocateBadgeBitmap();
    void SyncShellSelectFolder(bool force_reregister = false);
    void ApplyCustomFolderColor(const std::wstring& color_key);
    void RecordMetricsAndMaybeExit();

    // Everyday File Operations & Preview (BlinkFileActions.cpp)
    std::vector<std::wstring> SelectedPathsOfActivePane() const;
    std::vector<ops::RecycleBinItem> SelectedRecycleBinItemsOfPane(const FilePane& pane, bool fallback_focus = true) const;
    void StartRecycleToLocalTransfer(std::vector<ops::RecycleBinItem> items,
                                     std::wstring local_dest_dir,
                                     bool consume_from_recycle_bin);
    void StartRecycleToRemoteTransfer(std::vector<ops::RecycleBinItem> items,
                                      int target_remote_idx,
                                      std::wstring target_remote_dir,
                                      bool consume_from_recycle_bin);
    void CopySelected(bool is_cut);
    void PasteIntoActivePane();
    bool PasteClipboardDirectToActivePane(int mode); // 0=auto (PNG or TXT), 1=image PNG, 2=text TXT
    std::wstring ScopeKeyForPane(const FilePane& pane) const;
    void PersistPaneViewPrefs(const FilePane& pane, core::ViewApplyScope scope = core::ViewApplyScope::CurrentOnly);
    void ApplySortFieldToActivePane(core::SortField field);
    void ApplySortDirectionToActivePane(bool ascending);
    void ApplyViewScopeToActivePane(core::ViewApplyScope scope);
    void ResetViewOverrideForActivePane();
    void ApplyGroupByModeToActivePane(core::GroupByMode mode);
    void StartAsyncTransfer(std::vector<std::wstring> sources, std::wstring dest_dir, bool is_move);
    void DeleteSelected(bool permanent);
    static constexpr bool IsInlineItemEditMode(EditOverlayMode m) noexcept {
        return m == EditOverlayMode::RenameBox ||
               m == EditOverlayMode::RemoteNewFolderBox ||
               m == EditOverlayMode::RemoteNewTextFileBox;
    }
    static constexpr bool IsAutoCommitOnBlurMode(EditOverlayMode m) noexcept {
        return m == EditOverlayMode::FilterBox || IsInlineItemEditMode(m);
    }
    bool IsEditingPaneRow(int pane_idx, int vis_idx) const noexcept {
        return IsInlineItemEditMode(edit_mode_) &&
               inline_edit_tab_ == active_tab_ &&
               inline_edit_pane_ == pane_idx &&
               inline_edit_vis_row_ == vis_idx;
    }
    void RenderInlineItemEditBox(ID2D1DeviceContext* dc, const ui::RectF& edit_rc);
    void SyncInlineEditHwndBounds();
    void BeginInlineRenameForCreatedLocalPath(const std::wstring& created_full_path, bool is_dir);
    void BeginRemoteInlineCreate(EditOverlayMode mode);
    void CreateNewFolderInActivePane();
    void CreateNewTextFileInActivePane();
    void CreateFileFromTemplateInActivePane(uint32_t tpl_idx);
    void CompressSelectedToZipAsync();
    void RestoreSelectedRecycleBinItems(bool restore_all);
    void OpenSelectedRecycleBinOrigDir();
    void PurgeSelectedRecycleBinItems();
    void EmptyRecycleBinInteractive();
    void CopySelectedPathText();
    void OpenTerminalInActivePane();
    void ExecuteContextAction(CtxAction action, uint32_t shell_cmd_id = 0);
    void BeginRenameSelected();
    void CommitRenameText(const std::wstring& new_name);
    void UndoLastOp();
    void RedoLastOp();
    void LaunchShellHost(const std::vector<std::wstring>& paths, bool properties, POINT screen_pt, bool bg_mode = false);
    void OpenShareManager(const std::wstring& add_path = L"");
    void OpenSettingsCenter();
    void OpenRemoteManager();
    void ToggleMountRemoteProfile(int remote_idx);
    void SyncGlobalSummonHotkey();
    void HandleGlobalSummonHotkey();
    void ReleaseDriveHandles(wchar_t drive_letter);
    void ExpandFromQuickSearch(const std::wstring& query);
    void RevealTargetInBlink(const std::wstring& target_path);
    void RevealTargetsInPane(int tab_idx, int pane_idx,
                             const std::wstring& parent_dir,
                             const std::vector<std::wstring>& leaf_names,
                             bool push_history = true);
    void SpawnInProcessWindow();
    BlinkWindow* SpawnInProcessWindowWithOptions(StartupOptions child_opts);
    void DetachTabToNewWindow(int tab_idx, POINT screen_pt, bool begin_drag_move);
    void CloseTabAt(int tab_idx, bool record_history = true);
    void DuplicateTabAt(int tab_idx);
    void ReopenLastClosedTab();
    void RunPostFirstFrameInit();
    void DrainPendingExternalRequests();
    void PrewarmSpareWindow();
    void ActivateFromSpare(StartupOptions child_opts);
    void ShowOrUpdateTabGhost(POINT screen_pt, const std::wstring& title, bool merge_ready);
    void HideTabGhost();
    ops::ConflictResolution PromptTransferConflictFromWorker(const ops::TransferConflictInfo& info);
    void OpenPropertiesForActiveSelection();
    void OpenSshTerminalForRemoteProfile(const remote::RemoteProfile& prof,
                                         const std::wstring& remote_dir,
                                         const std::wstring& preferred_shell = L"");
    void OpenBlinkPropertiesForPath(const std::wstring& path,
                                    const std::wstring& display_name_override = L"",
                                    const std::wstring& display_location_override = L"");
    void ScanLanPeersAsync();
    void ConnectToLanPeer(int peer_idx);
    bool MigrateRemoteProfileToPeer(remote::RemoteProfile& prof, const remote::LanPeerInfo& peer);
    void SyncClipboardService();
    void HandleDebouncedLocalClipboard();
    void RefreshPreviewForSelection();
    void ExtractSelectedArchive();
    void RenderPreviewPane(ID2D1DeviceContext* dc, const ui::RectF& bounds);
    std::wstring BuildEntryThumbCacheKey(int pane_remote_idx, const std::wstring& full_path,
                                         uint64_t size_bytes, uint64_t modified_ft) const;
    bool TryDrawEntryThumbnail(ID2D1DeviceContext* dc, const ui::RectF& bounds,
                               const std::wstring& full_path, const std::wstring& file_name,
                               core::FileCategory category, uint64_t size_bytes,
                               bool is_cloud_offline, float corner_radius = 6.0f,
                               int pane_remote_idx = -1, uint64_t modified_ft = 0);
    uint64_t ThumbnailViewportOwnerId(int pane_idx) const noexcept {
        return (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)) << 2) |
               static_cast<uint64_t>(pane_idx & 3);
    }
    void TouchEntryThumbnailIfPending(const std::wstring& full_path, uint64_t size_bytes,
                                      int pane_remote_idx, uint64_t modified_ft) const noexcept;
    void PrefetchEntryThumbnail(const std::wstring& full_path, const std::wstring& file_name,
                                core::FileCategory category, uint64_t size_bytes,
                                bool is_cloud_offline, int pane_remote_idx,
                                uint64_t modified_ft, int target_px);

    // Theme & Animation
    void RefreshTheme(bool persist = false);
    void UpdateFocusBackdropState(bool window_active, HWND other_hwnd = nullptr);
    void KickAnimation();
    void SyncCtxMenuAimTimer() noexcept;

    // Rendering (BlinkRenderer.cpp + BlinkPaneRenderer.cpp)
    void InitTextFormats();
    void Render();
    void RenderPane(ID2D1DeviceContext* dc, int pane_idx, const ui::RectF& bounds, bool is_focused_pane);
    void RenderHomeView(ID2D1DeviceContext* dc, int pane_idx, const ui::RectF& bounds);
    void RenderThemeDrawer(ID2D1DeviceContext* dc, float W, float H);
    void RenderCommandPalette(ID2D1DeviceContext* dc, float W, float H);
    void ExecuteCommandPaletteIndex(int filtered_idx);
    void OpenTerminalInActivePane(const std::wstring& shell_cmd);
    void RenderActiveEditOverlay(ID2D1DeviceContext* dc, const ui::RectF& box_rect);

    static constexpr UINT kMsgDrivesReady = WM_APP + 1;
    static constexpr UINT kMsgListingReady = WM_APP + 2;
    static constexpr UINT kMsgIndexReady = WM_APP + 3;
    static constexpr UINT kMsgEditRedraw = WM_APP + 4;
    static constexpr UINT kMsgFirstRunPrompt = WM_APP + 5;
    static constexpr UINT kMsgDirChanged = WM_APP + 6;
    static constexpr UINT kMsgTransferDone = WM_APP + 7;
    static constexpr UINT kMsgLanPeersReady = WM_APP + 8;
    static constexpr UINT kMsgRemoteClipboard = WM_APP + 9;
    static constexpr UINT kMsgThumbReady = WM_APP + 10;
    static constexpr UINT kMsgTrayIcon = WM_APP + 11;
    static constexpr UINT kMsgShellMenuReady = WM_APP + 12;
    static constexpr UINT kMsgRemoteMutated = WM_APP + 13;
    static constexpr UINT kMsgUpdateReady = WM_APP + 14;
    static constexpr UINT kMsgExternalOpen = WM_APP + 15;
    static constexpr UINT kMsgPostInit = WM_APP + 16;
    static constexpr UINT kMsgWallpaperFrame = WM_APP + 17;
    static constexpr UINT kMsgRemoteAuthPrompt = WM_APP + 18;
    static constexpr UINT kMsgSshHostKeyPrompt = WM_APP + 19;
    static constexpr UINT kMsgRemoteClipboardImage = WM_APP + 20;
    static constexpr UINT kMsgRemotePreviewReady = WM_APP + 21;
    static constexpr UINT kMsgShellSelectItems = WM_APP + 22;
    static constexpr UINT kMsgSidebarTreeReady = WM_APP + 23;
    static constexpr UINT kMsgFolderSizesReady = WM_APP + 24;
    static constexpr UINT kMsgDeferredShellLaunch = WM_APP + 25;
    static constexpr UINT kMsgShellLaunchToast = WM_APP + 26;
    static constexpr UINT kMsgTransferConflictPrompt = WM_APP + 27;
    static constexpr UINT kMsgMultiUpdateReady = WM_APP + 28;
    static constexpr UINT_PTR kAnimTimerId = 1;
    static constexpr UINT_PTR kSpareWarmTimerId = 2;
    static constexpr UINT_PTR kClipDebounceTimerId = 3;
    static constexpr UINT_PTR kCtxMenuAimTimerId = 4;
    static constexpr UINT_PTR kTrayRetryTimerId = 5;
    static constexpr int kGlobalSummonHotkeyId = 0x424C;
    static constexpr int kQuickSearchHotkeyId = 0x424D;
    static constexpr float kTitleBarHeight = 40.0f;
    static constexpr float kToolbarHeight = 44.0f;
    static constexpr float kStatusBarHeight = 28.0f;
    static constexpr float kSidebarWidth = 216.0f;

    StartupOptions opts_;
    HWND hwnd_ = nullptr;
    HWND edit_hwnd_ = nullptr;
    WNDPROC orig_edit_proc_ = nullptr;
    HFONT edit_font_ = nullptr;
    EditOverlayMode edit_mode_ = EditOverlayMode::None;

    bool tracking_mouse_ = false;
    bool first_frame_recorded_ = false;
    bool bench_completed_ = false;
    double startup_ms_ = 0.0;
    double last_frame_ms_ = 0.0;
    double working_set_mb_ = 0.0;

    core::AppSettings settings_;
    core::ThemePalette palette_;
    ui::DCompHost host_;
    ui::ComPtr<ID2D1Bitmap1> wallpaper_bmp_;
    ui::AnimatedWallpaper animated_wallpaper_;
    bool show_video_settings_ = false;
    ui::ComPtr<ID2D1Bitmap1> app_logo_bmp_;
    ui::ComPtr<ID2D1Bitmap1> locate_badge_bmp_;
    ops::ShellSelectBridge shell_select_bridge_;
    std::wstring pending_shell_select_folder_;
    std::vector<std::wstring> pending_shell_select_paths_;

    std::vector<TabWorkspace> tabs_;
    int active_tab_ = 0;
    bool show_theme_drawer_ = false;
    bool show_preview_pane_ = false;
    bool compare_mode_ = false;
    int cmd_palette_sel_ = 0;
    bool global_search_mode_ = false;
    bool index_building_ = false;
    bool inactive_opaque_ = false;
    bool window_is_active_ = true;
    mutable std::mutex blk_index_mutex_;
    core::BlkIndex blk_index_;
    core::FolderSizeCache folder_size_cache_;
    std::shared_ptr<std::atomic<bool>> folder_size_cancel_[2];
    ops::UndoManager undo_mgr_;
    PreviewData preview_data_;
    CtxMenuState ctx_menu_;
    ShellMenuBridge shell_menu_bridge_;
    uint64_t next_shell_menu_gen_ = 1;
    float col_widths_[7] = {300.0f, 134.0f, 96.0f, 84.0f, 134.0f, 76.0f, 78.0f};
    int resizing_col_ = -1;
    float col_drag_start_x_ = 0.0f;
    float col_drag_start_w_ = 0.0f;
    std::wstring rename_target_path_;
    std::wstring rename_target_old_name_;
    int rename_target_remote_idx_ = -1;
    bool rename_target_is_dir_ = false;
    bool rename_is_fresh_local_create_ = false;
    int inline_edit_tab_ = -1;
    int inline_edit_pane_ = -1;
    int inline_edit_vis_row_ = -1;
    ui::RectF inline_edit_rect_{};
    RECT last_edit_hwnd_px_{};
    bool deferred_watcher_refresh_[2] = {false, false};
    std::vector<remote::RemoteProfile> remotes_;
    std::unordered_map<int, remote::RemoteConnState> remote_states_;
    remote::ShareConfig share_cfg_;
    std::vector<remote::LanPeerInfo> lan_peers_;
    bool lan_scanning_ = false;
    std::atomic<bool> shutting_down_{false};
    bool auth_prompt_open_ = false;
    int pending_auth_remote_idx_ = -1;
    int pending_auth_tab_idx_ = -1;
    int pending_auth_pane_idx_ = -1;
    std::wstring pending_auth_remote_dir_;
    std::wstring pending_auth_reason_;
    std::wstring pending_remote_clip_sender_;
    std::wstring pending_remote_clip_text_;
    std::wstring pending_remote_clip_img_sender_;
    std::string pending_remote_clip_img_mime_;
    uint32_t pending_remote_clip_img_w_ = 0;
    uint32_t pending_remote_clip_img_h_ = 0;
    std::string pending_remote_clip_img_bytes_;
    uint64_t preview_req_gen_ = 0;
    uint64_t ready_remote_preview_gen_ = 0;
    PreviewKind ready_remote_preview_kind_ = PreviewKind::Generic;
    std::wstring ready_remote_preview_full_path_;
    std::wstring ready_remote_preview_text_;
    std::wstring ready_remote_preview_img_file_;
    RemoteClipboardState remote_clipboard_;
    RecycleClipboardState recycle_clipboard_;
    bool internal_remote_drag_active_ = false;
    bool internal_remote_drag_dropped_ = false;
    int internal_remote_drag_src_idx_ = -1;
    remote::RemoteProfile internal_remote_drag_profile_;
    std::vector<RemoteTransferItem> internal_remote_drag_items_;
    bool internal_recycle_drag_active_ = false;
    bool internal_recycle_drag_dropped_ = false;
    bool internal_recycle_drop_is_remote_ = false;
    int internal_recycle_drop_ridx_ = -1;
    std::wstring internal_recycle_drop_dest_;
    bool internal_recycle_drop_consume_ = true;
    std::vector<ops::RecycleBinItem> internal_recycle_drag_items_;
    std::wstring status_toast_;
    std::wstring index_status_text_;
    int hovered_hit_ = -1;
    float mouse_x_dip_ = -1000.0f;
    float mouse_y_dip_ = -1000.0f;

    // Home card drag-reorder with mobile-style spring slot shifting
    int home_drag_group_ = 0; // 0=none, 1=places(1..N), 2=drives, 3=remotes
    int home_drag_src_slot_ = -1;
    int home_drag_target_slot_ = -1;
    bool home_drag_active_ = false;
    float home_drag_start_x_ = 0.0f;
    float home_drag_start_y_ = 0.0f;
    float home_drag_cur_x_ = 0.0f;
    float home_drag_cur_y_ = 0.0f;
    float home_drag_grab_dx_ = 0.0f;
    float home_drag_grab_dy_ = 0.0f;
    std::vector<ui::RectF> home_slot_rects_[3];
    std::vector<ui::SpringFloat> home_shift_x_;
    std::vector<ui::SpringFloat> home_shift_y_;

    // Tab drag-reorder & slider drag state
    int dragging_tab_ = -1;
    float drag_start_x_ = 0.0f;
    float drag_start_y_ = 0.0f;
    float drag_cur_x_ = 0.0f;
    float drag_cur_y_ = 0.0f;
    float drag_grab_offset_x_ = 0.0f;
    bool tab_drag_moved_ = false;
    bool tab_ghost_active_ = false;
    HWND tab_ghost_hwnd_ = nullptr;
    std::wstring tab_ghost_title_;
    bool tab_ghost_merge_ready_ = false;
    bool is_spare_ = false;
    int ctx_tab_idx_ = -1;
    std::vector<ClosedTabEntry> closed_tabs_;
    std::vector<PendingExternalRequest> pending_ext_reqs_;
    bool merge_hint_active_ = false;
    int dragging_slider_ = 0; // 0=none, 1=glass, 2=opacity, 3=wp_clarity, 4=wp_opacity, 5=wp_fps
    ui::RectF glass_slider_rect_{};
    ui::RectF opacity_slider_rect_{};
    ui::RectF wp_clarity_slider_rect_{};
    ui::RectF wp_opacity_slider_rect_{};
    ui::RectF wp_fps_slider_rect_{};
    ui::RectF drawer_rect_{};
    ui::RectF drawer_scroll_track_{};
    ui::RectF drawer_scroll_thumb_{};
    float drawer_scroll_y_ = 0.0f;
    float drawer_max_scroll_ = 0.0f;
    bool dragging_drawer_scroll_ = false;
    float drawer_scroll_drag_start_y_ = 0.0f;
    float drawer_scroll_drag_start_off_ = 0.0f;

    void ApplySliderDrag(int slider_id, float x_dip, bool persist);
    bool ResolveDropTarget(float x_dip, float y_dip, std::wstring& out_dir, ui::RectF& out_rect) const;
    void UpdateMarqueeSelection();
    void RegisterOleDropTarget();
    void RevokeOleDropTarget();
    void SyncPaneWatchers();
    void SaveTabSession();
    void InitTrayIcon();
    void EnsureTrayIconWithRetry();
    void WakeWindowToFront();
    void RemoveTrayIcon();
    void ShowTrayContextMenu();
    void HandleCloseRequest();
    void CloseAllBlinkInstances();

    bool tray_added_ = false;
    bool tray_retry_timer_active_ = false;
    int tray_retry_count_ = 0;
    UINT msg_taskbar_created_ = 0;
    bool global_hotkey_registered_ = false;
    bool quick_search_hotkey_registered_ = false;
    quicksearch::QuickSearchBar quick_search_bar_;
    bool force_exit_ = false;

    core::DirWatcher pane_watchers_[2];

    // Rubber-band marquee selection state
    bool marquee_active_ = false;
    int marquee_pane_ = 0;
    float marquee_start_x_ = 0.0f;
    float marquee_start_y_ = 0.0f;
    float marquee_cur_x_ = 0.0f;
    float marquee_cur_y_ = 0.0f;
    std::vector<uint8_t> marquee_base_sel_;

    // OLE cross-process & dual-pane drag-drop state
    bool pending_file_drag_ = false;
    int file_drag_pane_ = 0;
    float file_drag_start_x_ = 0.0f;
    float file_drag_start_y_ = 0.0f;
    void* drop_target_ = nullptr; // IDropTarget*
    bool drop_hover_active_ = false;
    ui::RectF drop_hover_rect_{};
    std::wstring drop_hover_label_;
    bool is_default_fm_ = false;

    // Non-blocking background transfer progress state (with live %, MB/s & cancel)
    bool transfer_active_ = false;
    float transfer_phase_ = 0.0f;
    std::wstring transfer_label_;
    std::wstring transfer_result_toast_;
    std::wstring pending_reveal_after_transfer_;
    std::wstring pending_sidebar_refresh_local_;
    std::atomic<bool> transfer_cancel_{false};
    std::atomic<uint64_t> transfer_done_bytes_{0};
    std::atomic<uint64_t> transfer_total_bytes_{0};
    int64_t transfer_start_qpc_ = 0;

    ui::RectF max_button_rect_{};
    ui::RectF addr_bar_rect_{};
    ui::RectF filter_box_rect_{};
    ui::RectF sidebar_rect_{};
    float sidebar_scroll_y_ = 0.0f;
    float sidebar_max_scroll_ = 0.0f;
    bool resizing_sidebar_ = false;
    float sidebar_drag_start_x_ = 0.0f;
    float sidebar_drag_start_w_ = 224.0f;
    core::SidebarTreeState sidebar_tree_;
    std::vector<SidebarToggleTarget> sidebar_toggle_targets_;
    std::vector<core::FlatSidebarTreeItem> sidebar_tree_rows_;
    core::FlatSidebarTreeItem ctx_tree_item_{};
    std::vector<PathCrumb> active_crumbs_;
    std::vector<HitTarget> hits_;

    ui::SpringFloat tab_ind_x_;
    ui::SpringFloat tab_ind_w_;
    ui::SpringFloat drawer_anim_;
    ui::SpringFloat preview_anim_;
    ui::SpringFloat ctx_anim_;
    ui::SpringFloat pane_enter_anim_[2];
    bool tab_ind_initialized_ = false;
    int64_t last_tick_qpc_ = 0;
    bool animating_ = false;
    bool ctx_aim_timer_active_ = false;

    mutable std::mutex data_mutex_;
    std::vector<core::DriveInfo> drives_;
    std::vector<core::KnownPlace> places_;
    std::queue<AsyncListingResult> listing_queue_;
    std::queue<RemotePaneMutation> remote_mutation_queue_;
    std::queue<remote::RemoteEditSyncEvent> remote_edit_sync_queue_;
    std::queue<SidebarTreeLoadResult> sidebar_tree_queue_;
    std::queue<FolderSizeBatchResult> folder_size_queue_;
    std::queue<PendingShellLaunch> pending_shell_launches_;
    std::wstring pending_launch_toast_;

    // Cached D2D text formats
    ui::ComPtr<IDWriteTextFormat> fmt_title_;
    ui::ComPtr<IDWriteTextFormat> fmt_body_;
    ui::ComPtr<IDWriteTextFormat> fmt_body_bold_;
    ui::ComPtr<IDWriteTextFormat> fmt_small_;
    ui::ComPtr<IDWriteTextFormat> fmt_right_;
    ui::ComPtr<IDWriteTextFormat> fmt_center_;

    // Declared last so worker threads are joined before mutexes, queues, and shared state are destroyed.
    core::ThreadPool pool_;
};

// Remote pinned favorite encoding ("__BLINK_PIN_REMOTE__:<profile_name>:<remote_dir>").
std::wstring EncodeRemotePin(const std::wstring& profile_name, const std::wstring& remote_dir);
bool DecodeRemotePin(const std::wstring& pin, std::wstring& out_profile_name, std::wstring& out_remote_dir);

// Shared remote path helpers (used by DragDrop, Clipboard, and Remote-to-Remote transfers).
bool IsRemotePathInsideOrEqual(const std::wstring& child_raw, const std::wstring& parent_raw);
std::vector<RemoteDragItem> ExpandRemoteDragItems(const remote::RemoteProfile& prof,
                                                  const std::vector<RemoteDragItem>& roots);

} // namespace blink::app
