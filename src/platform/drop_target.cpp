#include "platform/drop_target.hpp"

#include "platform/encoding.hpp"

#include <shellapi.h>

namespace peek::platform {

DesktopDropTarget::DesktopDropTarget(DropTargetCallbacks callbacks)
    : callbacks_(std::move(callbacks)) {}

STDMETHODIMP DesktopDropTarget::QueryInterface(REFIID riid, void** ppv) noexcept {
    if (ppv == nullptr) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropTarget)) {
        *ppv = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) DesktopDropTarget::AddRef() noexcept {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) DesktopDropTarget::Release() noexcept {
    const ULONG remaining = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        delete this;
    }
    return remaining;
}

bool DesktopDropTarget::HasHdropFormat(IDataObject* data_obj) noexcept {
    if (data_obj == nullptr) return false;
    FORMATETC fmt{};
    fmt.cfFormat = CF_HDROP;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;
    return SUCCEEDED(data_obj->QueryGetData(&fmt));
}

std::vector<std::string> DesktopDropTarget::ExtractHdropFiles(IDataObject* data_obj) {
    std::vector<std::string> paths;
    if (data_obj == nullptr) return paths;

    FORMATETC fmt{};
    fmt.cfFormat = CF_HDROP;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;

    STGMEDIUM med{};
    if (FAILED(data_obj->GetData(&fmt, &med))) {
        return paths;
    }

    auto hdrop = static_cast<HDROP>(GlobalLock(med.hGlobal));
    if (hdrop != nullptr) {
        const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFU, nullptr, 0);
        paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
            if (len > 0) {
                std::wstring buf(len + 1U, L'\0');
                if (DragQueryFileW(hdrop, i, buf.data(), len + 1U) > 0) {
                    buf.resize(len);
                    paths.push_back(WideToUtf8(buf));
                }
            }
        }
        GlobalUnlock(med.hGlobal);
    }
    ReleaseStgMedium(&med);
    return paths;
}

DWORD DesktopDropTarget::ChooseEffect(DWORD key_state, DWORD allowed_effects) noexcept {
    if ((key_state & MK_CONTROL) != 0 && (allowed_effects & DROPEFFECT_COPY) != 0) {
        return DROPEFFECT_COPY;
    }
    if ((allowed_effects & DROPEFFECT_MOVE) != 0) {
        return DROPEFFECT_MOVE;
    }
    if ((allowed_effects & DROPEFFECT_COPY) != 0) {
        return DROPEFFECT_COPY;
    }
    return DROPEFFECT_NONE;
}

STDMETHODIMP DesktopDropTarget::DragEnter(
    IDataObject* data_obj,
    DWORD key_state,
    POINTL pt,
    DWORD* effect) noexcept {
    if (effect == nullptr) return E_POINTER;
    try {
        accepts_current_drag_ = HasHdropFormat(data_obj);
        if (!accepts_current_drag_) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        *effect = ChooseEffect(key_state, *effect);
        if (callbacks_.on_drag_over) {
            callbacks_.on_drag_over({pt.x, pt.y});
        }
        return S_OK;
    } catch (...) {
        *effect = DROPEFFECT_NONE;
        return E_FAIL;
    }
}

STDMETHODIMP DesktopDropTarget::DragOver(DWORD key_state, POINTL pt, DWORD* effect) noexcept {
    if (effect == nullptr) return E_POINTER;
    try {
        if (!accepts_current_drag_) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        *effect = ChooseEffect(key_state, *effect);
        if (callbacks_.on_drag_over) {
            callbacks_.on_drag_over({pt.x, pt.y});
        }
        return S_OK;
    } catch (...) {
        *effect = DROPEFFECT_NONE;
        return E_FAIL;
    }
}

STDMETHODIMP DesktopDropTarget::DragLeave() noexcept {
    try {
        accepts_current_drag_ = false;
        if (callbacks_.on_drag_leave) {
            callbacks_.on_drag_leave();
        }
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

STDMETHODIMP DesktopDropTarget::Drop(
    IDataObject* data_obj,
    DWORD key_state,
    POINTL pt,
    DWORD* effect) noexcept {
    if (effect == nullptr) return E_POINTER;
    try {
        const bool ok = accepts_current_drag_ && HasHdropFormat(data_obj);
        accepts_current_drag_ = false;
        if (!ok) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        const DWORD chosen = ChooseEffect(key_state, *effect);
        *effect = chosen;
        auto files = ExtractHdropFiles(data_obj);
        if (!files.empty() && callbacks_.on_drop) {
            callbacks_.on_drop(std::move(files), {pt.x, pt.y}, chosen == DROPEFFECT_COPY);
        }
        return S_OK;
    } catch (...) {
        *effect = DROPEFFECT_NONE;
        return E_FAIL;
    }
}

} // namespace peek::platform
