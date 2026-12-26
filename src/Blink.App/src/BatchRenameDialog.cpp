#include "BatchRenameDialog.h"

#include <algorithm>
#include <dwmapi.h>

namespace blink::app {

namespace {

enum CtrlId : int {
    kIdFind = 301,
    kIdReplace = 302,
    kIdPrefix = 303,
    kIdSuffix = 304,
    kIdNumbering = 305,
    kIdPreview = 306,
    kIdStatus = 307,
    kIdOk = 308,
    kIdCancel = 309
};

struct BatchDlgState {
    const std::vector<std::wstring>* paths = nullptr;
    const remote::RemoteProfile* remote_prof = nullptr;
    const std::vector<ops::BatchRenameInputItem>* remote_items = nullptr;
    const std::vector<std::wstring>* remote_siblings = nullptr;
    ops::UndoManager* undo = nullptr;
    std::wstring* out_msg = nullptr;
    std::vector<ops::BatchRenamePreview> plan;
    bool has_conflict = false;
    bool accepted = false;
    bool done = false;
    HFONT font = nullptr;
    HWND ed_find = nullptr;
    HWND ed_replace = nullptr;
    HWND ed_prefix = nullptr;
    HWND ed_suffix = nullptr;
    HWND chk_num = nullptr;
    HWND lb_preview = nullptr;
    HWND lbl_status = nullptr;
    HWND btn_ok = nullptr;
};

std::wstring GetEditText(HWND h) {
    if (!h) return {};
    const int n = GetWindowTextLengthW(h);
    if (n <= 0) return {};
    std::wstring s(static_cast<size_t>(n), L'\0');
    GetWindowTextW(h, s.data(), n + 1);
    return s;
}

void RefreshPreview(BatchDlgState* st) {
    if (!st || (!st->paths && !st->remote_items) || !st->lb_preview) return;
    const std::wstring find_s = GetEditText(st->ed_find);
    const std::wstring rep_s = GetEditText(st->ed_replace);
    const std::wstring pre_s = GetEditText(st->ed_prefix);
    const std::wstring suf_s = GetEditText(st->ed_suffix);
    const bool num = (SendMessageW(st->chk_num, BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (st->remote_prof && st->remote_items) {
        const std::vector<std::wstring> empty_sibs;
        const auto& sibs = st->remote_siblings ? *st->remote_siblings : empty_sibs;
        const bool case_sens = (st->remote_prof->protocol == remote::RemoteProtocol::Sftp);
        st->plan = ops::PreviewBatchRenameItems(*st->remote_items, sibs, find_s, rep_s, pre_s, suf_s,
                                                num, true, case_sens);
    } else {
        st->plan = ops::PreviewBatchRename(*st->paths, find_s, rep_s, pre_s, suf_s, num);
    }
    SendMessageW(st->lb_preview, LB_RESETCONTENT, 0, 0);

    int conflicts = 0;
    int changed = 0;
    for (const auto& item : st->plan) {
        if (item.conflict) ++conflicts;
        if (item.old_name != item.new_name) ++changed;
        std::wstring row = item.old_name + L"   →   " + item.new_name;
        if (item.conflict) row += L"   [重名冲突]";
        SendMessageW(st->lb_preview, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
    }
    st->has_conflict = (conflicts > 0);
    std::wstring status = L"共 " + std::to_wstring(st->plan.size()) + L" 项，预计修改 " +
                          std::to_wstring(changed) + L" 项";
    if (conflicts > 0) {
        status += L"  ⚠ 检测到 " + std::to_wstring(conflicts) + L" 处重名冲突，请调整规则";
    }
    SetWindowTextW(st->lbl_status, status.c_str());
    EnableWindow(st->btn_ok, (!st->has_conflict && changed > 0) ? TRUE : FALSE);
}

LRESULT CALLBACK BatchDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<BatchDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = static_cast<BatchDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            st->font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style,
                          int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(
                    (wcscmp(cls, L"EDIT") == 0 || wcscmp(cls, L"LISTBOX") == 0) ? WS_EX_CLIENTEDGE : 0,
                    cls, txt, WS_CHILD | WS_VISIBLE | style,
                    x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                    cs->hInstance, nullptr);
                if (c && st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            mk(L"STATIC", L"查找文本：", 0, 16, 16, 84, 22, 0);
            st->ed_find = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 102, 14, 170, 24, kIdFind);

            mk(L"STATIC", L"替换为：", 0, 290, 16, 70, 22, 0);
            st->ed_replace = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 362, 14, 174, 24, kIdReplace);

            mk(L"STATIC", L"添加前缀：", 0, 16, 48, 84, 22, 0);
            st->ed_prefix = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 102, 46, 170, 24, kIdPrefix);

            mk(L"STATIC", L"添加后缀：", 0, 290, 48, 70, 22, 0);
            st->ed_suffix = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 362, 46, 174, 24, kIdSuffix);

            st->chk_num = mk(L"BUTTON", L"自动追加顺序编号（_001, _002…）",
                             BS_AUTOCHECKBOX | WS_TABSTOP, 16, 80, 280, 24, kIdNumbering);

            mk(L"STATIC", L"实时预览（原名称 → 新名称）：", 0, 16, 110, 280, 20, 0);
            st->lb_preview = mk(L"LISTBOX", L"", WS_VSCROLL | LBS_NOINTEGRALHEIGHT,
                                16, 134, 520, 180, kIdPreview);

            st->lbl_status = mk(L"STATIC", L"", 0, 16, 322, 520, 20, kIdStatus);

            st->btn_ok = mk(L"BUTTON", L"执行重命名", BS_DEFPUSHBUTTON | WS_TABSTOP,
                            348, 352, 96, 30, kIdOk);
            mk(L"BUTTON", L"取消", WS_TABSTOP, 452, 352, 84, 30, kIdCancel);

            RefreshPreview(st);
            SetFocus(st->ed_find);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if ((id == kIdFind || id == kIdReplace || id == kIdPrefix || id == kIdSuffix) &&
                code == EN_CHANGE) {
                RefreshPreview(st);
                return 0;
            }
            if (id == kIdNumbering && code == BN_CLICKED) {
                RefreshPreview(st);
                return 0;
            }
            if (id == kIdOk && st && !st->has_conflict) {
                if (st->remote_prof) {
                    int renamed = 0;
                    std::wstring err;
                    bool ok_all = true;
                    for (const auto& item : st->plan) {
                        if (item.old_name == item.new_name) continue;
                        const std::wstring src_norm = remote::NormalizeRemotePath(item.full_old_path);
                        const size_t sl = src_norm.find_last_of(L'/');
                        const std::wstring parent = (sl == std::wstring::npos || sl == 0) ? L"/" : src_norm.substr(0, sl);
                        const std::wstring dst_norm = (parent == L"/") ? (L"/" + item.new_name) : (parent + L"/" + item.new_name);
                        const auto r = remote::RemoteMove(*st->remote_prof, src_norm, dst_norm, false);
                        if (!r.ok) {
                            err = L"远端重命名 " + item.old_name + L" 失败：" + r.message;
                            ok_all = false;
                            break;
                        }
                        remote::RemoveCachedRemoteDir(*st->remote_prof, src_norm);
                        remote::RemoveCachedRemoteDir(*st->remote_prof, parent);
                        remote::RenameSavedRemoteFile(*st->remote_prof, src_norm, dst_norm);
                        ++renamed;
                    }
                    st->accepted = ok_all && renamed > 0;
                    if (st->out_msg) {
                        *st->out_msg = ok_all
                            ? (L"远端批量重命名完成（已重命名 " + std::to_wstring(renamed) + L" 项）")
                            : err;
                    }
                } else {
                    const auto res = ops::ExecuteBatchRename(st->plan, st->undo);
                    st->accepted = res.ok;
                    if (st->out_msg) {
                        *st->out_msg = res.ok
                            ? (L"批量重命名完成（" + std::to_wstring(st->plan.size()) + L" 项，可 Ctrl+Z 撤销）")
                            : res.message;
                    }
                }
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == kIdCancel && st) {
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (st && st->font) {
                DeleteObject(st->font);
                st->font = nullptr;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool ShowBatchRenameDialog(HWND owner,
                           const std::vector<std::wstring>& paths,
                           ops::UndoManager& undo_mgr,
                           std::wstring* out_message) {
    if (paths.size() < 2) return false;

    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* cls = L"BlinkBatchRenameDialogClass";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &BatchDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        registered = true;
    }

    BatchDlgState st;
    st.paths = &paths;
    st.undo = &undo_mgr;
    st.out_msg = out_message;

    RECT orc{};
    GetWindowRect(owner, &orc);
    const int w = 568;
    const int h = 432;
    const int x = orc.left + std::max(0, static_cast<int>((orc.right - orc.left - w) / 2));
    const int y = orc.top + std::max(0, static_cast<int>((orc.bottom - orc.top - h) / 2));

    EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        cls,
        L"Blink — 批量重命名",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        x, y, w, h,
        owner, nullptr, inst, &st);

    if (dlg) {
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);
        MSG msg{};
        while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(dlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    return st.accepted;
}

bool ShowRemoteBatchRenameDialog(HWND owner,
                                 const remote::RemoteProfile& profile,
                                 const std::vector<ops::BatchRenameInputItem>& items,
                                 const std::vector<std::wstring>& existing_sibling_names,
                                 std::wstring* out_message) {
    if (items.size() < 2) return false;

    static bool registered_check = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* cls = L"BlinkBatchRenameDialogClass";
    WNDCLASSEXW probe{sizeof(probe)};
    if (!registered_check && !GetClassInfoExW(inst, cls, &probe)) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &BatchDlgProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        registered_check = true;
    }

    BatchDlgState st;
    st.remote_prof = &profile;
    st.remote_items = &items;
    st.remote_siblings = &existing_sibling_names;
    st.out_msg = out_message;

    RECT orc{};
    if (owner && IsWindow(owner)) GetWindowRect(owner, &orc);
    const int w = 568;
    const int h = 432;
    const int x = (owner && IsWindow(owner)) ? (orc.left + std::max(0, static_cast<int>((orc.right - orc.left - w) / 2))) : CW_USEDEFAULT;
    const int y = (owner && IsWindow(owner)) ? (orc.top + std::max(0, static_cast<int>((orc.bottom - orc.top - h) / 2))) : CW_USEDEFAULT;

    if (owner && IsWindow(owner)) EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        cls,
        L"Blink — 远端批量重命名",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        x, y, w, h,
        owner, nullptr, inst, &st);

    if (dlg) {
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);
        MSG msg{};
        while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(dlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return st.accepted;
}

} // namespace blink::app
