#include "pch.h"

#include "clipboard.h"

#include <cstring>
#include <limits>

namespace gamesnap {

    HRESULT SdrClipboard::write_if_newer(Image const& image, Clock::time_point created) {
        // 持锁到发布结束，使检查和写入保持同一顺序，也只需同时准备一份 DIB。
        std::scoped_lock lock(mutex_);
        if (last_written_ && created <= *last_written_)
            return S_FALSE;

        const auto row_bytes = static_cast<std::size_t>(image.width) * 4;
        const auto bytes = static_cast<std::size_t>(image.stride) * image.height;
        if (bytes == 0 || image.stride != row_bytes || image.pixels.size() < bytes ||
            !std::in_range<LONG>(image.height) || bytes > std::numeric_limits<DWORD>::max())
            return E_INVALIDARG;

        // CF_DIB 从 BITMAPINFOHEADER 开始，负高度对应 Image 自上而下的紧凑 BGRA8 行。
        BITMAPINFOHEADER header{};
        header.biSize = sizeof(header);
        header.biWidth = static_cast<LONG>(image.width);
        header.biHeight = -static_cast<LONG>(image.height);
        header.biPlanes = 1;
        header.biBitCount = 32;
        header.biCompression = BI_RGB;
        header.biSizeImage = static_cast<DWORD>(bytes);

        const HGLOBAL dib = ::GlobalAlloc(GMEM_MOVEABLE, sizeof(header) + bytes);
        if (!dib)
            return E_OUTOFMEMORY;
        ScopeExit free_dib([dib] { ::GlobalFree(dib); });
        auto* data = static_cast<std::uint8_t*>(::GlobalLock(dib));
        if (!data)
            return HRESULT_FROM_WIN32(::GetLastError());
        std::memcpy(data, &header, sizeof(header));
        std::memcpy(data + sizeof(header), image.pixels.data(), bytes);
        ::GlobalUnlock(dib);

        // EmptyClipboard 需要有效的 owner。立即提交完整位图后即可销毁临时窗口。
        const HWND owner = ::CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
                                             HWND_MESSAGE, nullptr, nullptr, nullptr);
        if (!owner)
            return HRESULT_FROM_WIN32(::GetLastError());
        ScopeExit destroy_owner([owner] { ::DestroyWindow(owner); });
        for (int attempt = 0; !::OpenClipboard(owner); ++attempt) {
            if (attempt == 4)
                return HRESULT_FROM_WIN32(::GetLastError());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ScopeExit close_clipboard([] { ::CloseClipboard(); });
        if (!::EmptyClipboard() || !::SetClipboardData(CF_DIB, dib))
            return HRESULT_FROM_WIN32(::GetLastError());

        free_dib.dismiss();  // SetClipboardData 成功后由系统持有 dib。
        last_written_ = created;
        return S_OK;
    }

}  // namespace gamesnap
