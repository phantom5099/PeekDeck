#pragma once

#include "core/types.hpp"

#include <windows.h>
#include <oleidl.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace peek::platform {

struct DropTargetCallbacks {
    std::function<void(core::PxPoint screen_pt)> on_drag_over;
    std::function<void()> on_drag_leave;
    std::function<void(std::vector<std::string> files_utf8, core::PxPoint screen_pt, bool copy_mode)> on_drop;
};

class DesktopDropTarget final : public IDropTarget {
public:
    explicit DesktopDropTarget(DropTargetCallbacks callbacks);

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override;
    STDMETHODIMP_(ULONG) AddRef() noexcept override;
    STDMETHODIMP_(ULONG) Release() noexcept override;

    // IDropTarget
    STDMETHODIMP DragEnter(IDataObject* data_obj, DWORD key_state, POINTL pt, DWORD* effect) noexcept override;
    STDMETHODIMP DragOver(DWORD key_state, POINTL pt, DWORD* effect) noexcept override;
    STDMETHODIMP DragLeave() noexcept override;
    STDMETHODIMP Drop(IDataObject* data_obj, DWORD key_state, POINTL pt, DWORD* effect) noexcept override;

private:
    ~DesktopDropTarget() = default;
    [[nodiscard]] static bool HasHdropFormat(IDataObject* data_obj) noexcept;
    [[nodiscard]] static std::vector<std::string> ExtractHdropFiles(IDataObject* data_obj);
    [[nodiscard]] static DWORD ChooseEffect(DWORD key_state, DWORD allowed_effects) noexcept;

    std::atomic<ULONG> ref_count_{1};
    DropTargetCallbacks callbacks_;
    bool accepts_current_drag_{false};
};

} // namespace peek::platform
