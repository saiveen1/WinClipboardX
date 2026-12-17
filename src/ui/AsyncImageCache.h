#pragma once

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winclipboardx {

// Notifications contain only a client generation, never a pointer to a window object.
inline constexpr UINT kAsyncImageReadyMessage = WM_APP + 73;

struct DecodedImage {
    int width = 0;
    int height = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    std::vector<std::uint32_t> pixels;
    void Draw(HDC dc, const RECT& destination) const;
};

struct ImageDecodeRequest {
    std::wstring preferredPath;
    std::wstring fallbackPath;
    std::wstring storeRoot;
    int maxWidth = 64;
    int maxHeight = 64;
    COLORREF background = RGB(240, 244, 249);
};

class AsyncImageCache {
public:
    using Decoder = std::function<std::shared_ptr<DecodedImage>(const ImageDecodeRequest&)>;
    explicit AsyncImageCache(size_t byteBudget = 32U * 1024U * 1024U, Decoder decoder = {},
                             std::chrono::milliseconds retryDelay = std::chrono::seconds(2));
    ~AsyncImageCache();
    AsyncImageCache(const AsyncImageCache&) = delete;
    AsyncImageCache& operator=(const AsyncImageCache&) = delete;

    static AsyncImageCache& Shared();
    static ULONG_PTR NewClientId();
    std::shared_ptr<const DecodedImage> Request(const ImageDecodeRequest& request, HWND window, ULONG_PTR client);
    void Cancel(ULONG_PTR client);
    void WaitForIdle();
    size_t ResidentBytes() const;

private:
    using Clock = std::chrono::steady_clock;
    struct Subscriber { HWND window; ULONG_PTR client; };
    struct Entry {
        ImageDecodeRequest request;
        std::shared_ptr<const DecodedImage> image;
        std::vector<Subscriber> subscribers;
        unsigned long long lastUsed = 0;
        Clock::time_point retryAfter = Clock::time_point::min();
        bool terminalFailure = false;
        bool pending = false;
        bool keepWithoutSubscribers = false;
    };
    void Run();
    void QueueDecode(const std::wstring& key);
    void Trim();
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable idle_;
    std::unordered_map<std::wstring, Entry> entries_;
    std::deque<std::wstring> queue_;
    size_t byteBudget_;
    size_t residentBytes_ = 0;
    unsigned long long clock_ = 0;
    bool stopping_ = false;
    // Pending entries cannot be trimmed. Map rehashing preserves their addresses.
    Entry* active_ = nullptr; // Protected by mutex_, like queue_.
    Decoder decoder_;
    const std::chrono::milliseconds retryDelay_;
    std::thread worker_;
};

} // namespace winclipboardx
