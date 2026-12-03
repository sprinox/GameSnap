#pragma once

#include "common.h"

namespace gamesnap {

    // 同一个编码池的所有线程共用。返回 S_FALSE 表示已有相同或更新的截图。
    class SdrClipboard {
    public:
        HRESULT write_if_newer(Image const& image, Clock::time_point created);

    private:
        std::mutex mutex_;
        std::optional<Clock::time_point> last_written_;
    };

}  // namespace gamesnap
