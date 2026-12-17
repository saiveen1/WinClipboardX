#include "ui/AsyncImageCache.h"

#include <propidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>

#include "app/AppPaths.h"
#include "app/DataRootLocator.h"

namespace winclipboardx {
namespace {

std::wstring Key(const ImageDecodeRequest& request) {
    // Length prefixes make keys unambiguous even for unusual filenames.
    std::wstring key;
    for (const auto* value : {&request.storeRoot, &request.preferredPath, &request.fallbackPath}) {
        key += std::to_wstring(value->size()) + L":" + *value;
    }
    return key + L":" + std::to_wstring(request.maxWidth) + L":" + std::to_wstring(request.maxHeight) +
        L":" + std::to_wstring(request.background);
}

std::shared_ptr<DecodedImage> Decode(const ImageDecodeRequest& request) {
    // The codec and filesystem are confined to the worker. Only bounded DIB pixels
    // cross to the UI; no file-backed GDI+ object remains in the cache.
    auto root = request.storeRoot;
    const auto absolute = [&root](const std::wstring& candidate) {
        if (candidate.empty()) return std::wstring{};
        const std::filesystem::path path(candidate);
        if (path.is_absolute()) return path.wstring();
        if (root.empty()) root = DataRootLocator::ResolveActiveDataDirectory(
            AppPaths::BootstrapPath(), AppPaths::DefaultDataDirectory());
        return root.empty() ? std::wstring{} : (std::filesystem::path(root) / path).wstring();
    };
    for (const auto* candidate : {&request.preferredPath, &request.fallbackPath}) {
        const auto path = absolute(*candidate);
        if (path.empty()) continue;
        Gdiplus::Image source(path.c_str());
        const auto width = source.GetWidth(), height = source.GetHeight();
        if (source.GetLastStatus() != Gdiplus::Ok || width == 0 || height == 0 ||
            static_cast<unsigned long long>(width) * height > 100000000ULL) continue;
        const auto scale = std::min({1.0, static_cast<double>(request.maxWidth) / width,
                                    static_cast<double>(request.maxHeight) / height});
        auto result = std::make_shared<DecodedImage>();
        result->sourceWidth = static_cast<int>(width);
        result->sourceHeight = static_cast<int>(height);
        result->width = std::max(1, static_cast<int>(width * scale));
        result->height = std::max(1, static_cast<int>(height * scale));
        Gdiplus::Bitmap bitmap(result->width, result->height, PixelFormat32bppARGB);
        if (bitmap.GetLastStatus() != Gdiplus::Ok) continue;
        {
            Gdiplus::Graphics graphics(&bitmap);
            graphics.Clear(Gdiplus::Color(255, GetRValue(request.background), GetGValue(request.background), GetBValue(request.background)));
            graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
            graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            Gdiplus::ImageAttributes attributes;
            attributes.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
            if (graphics.DrawImage(&source, Gdiplus::Rect(0, 0, result->width, result->height),
                                   0, 0, static_cast<INT>(width), static_cast<INT>(height),
                                   Gdiplus::UnitPixel, &attributes) != Gdiplus::Ok) continue;
        }
        Gdiplus::Rect bounds(0, 0, result->width, result->height);
        Gdiplus::BitmapData data{};
        if (bitmap.LockBits(&bounds, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) continue;
        result->pixels.resize(static_cast<size_t>(result->width) * result->height);
        for (int y = 0; y < result->height; ++y) {
            std::memcpy(result->pixels.data() + static_cast<size_t>(y) * result->width,
                        static_cast<const unsigned char*>(data.Scan0) + static_cast<ptrdiff_t>(y) * data.Stride,
                        static_cast<size_t>(result->width) * sizeof(std::uint32_t));
        }
        bitmap.UnlockBits(&data);
        return result;
    }
    return {};
}

} // namespace

void DecodedImage::Draw(HDC dc, const RECT& destination) const {
    if (pixels.empty() || width <= 0 || height <= 0) return;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    ::StretchDIBits(dc, destination.left, destination.top, destination.right - destination.left,
                   destination.bottom - destination.top, 0, 0, width, height, pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
}

AsyncImageCache::AsyncImageCache(size_t byteBudget, Decoder decoder, std::chrono::milliseconds retryDelay)
    : byteBudget_(byteBudget), decoder_(std::move(decoder)), retryDelay_(retryDelay), worker_([this] { Run(); }) {}

AsyncImageCache::~AsyncImageCache() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    ready_.notify_all();
    worker_.join();
}

AsyncImageCache& AsyncImageCache::Shared() { static AsyncImageCache cache; return cache; }
ULONG_PTR AsyncImageCache::NewClientId() { static std::atomic<ULONG_PTR> next{0}; return ++next; }

std::shared_ptr<const DecodedImage> AsyncImageCache::Request(
    const ImageDecodeRequest& request, HWND window, ULONG_PTR client) {
    if (request.preferredPath.empty() && request.fallbackPath.empty()) return {};
    auto bounded = request;
    bounded.maxWidth = std::clamp(bounded.maxWidth, 1, 1024);
    bounded.maxHeight = std::clamp(bounded.maxHeight, 1, 1024);
    const auto key = Key(bounded);
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = entries_[key];
    entry.lastUsed = ++clock_;
    if (entry.image) return entry.image;
    const bool subscribed = window != nullptr && client != 0;
    if (entry.terminalFailure || (!subscribed && entry.retryAfter > Clock::now())) return {};
    if (!entry.pending) entry.keepWithoutSubscribers = false;
    if (!subscribed) entry.keepWithoutSubscribers = true;
    if (subscribed && std::none_of(entry.subscribers.begin(), entry.subscribers.end(),
        [=](const Subscriber& s) { return s.window == window && s.client == client; })) {
        entry.subscribers.push_back({window, client});
    }
    if (!entry.pending) {
        entry.request = std::move(bounded);
        QueueDecode(key);
    }
    return {};
}

void AsyncImageCache::QueueDecode(const std::wstring& key) {
    entries_.at(key).pending = true;
    if (queue_.size() >= 64) {
        const auto stale = entries_.find(queue_.front());
        if (stale->second.retryAfter == Clock::time_point::min()) {
            entries_.erase(stale);
        } else {
            stale->second.pending = false;
            stale->second.subscribers.clear();
        }
        queue_.pop_front();
    }
    queue_.push_back(key);
    ready_.notify_one();
}

void AsyncImageCache::Cancel(ULONG_PTR client) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ && queue_.empty()) return;
    // Only pending requests have subscribers. Leave resident pixels and failures alone.
    const auto unsubscribe = [client](Entry& entry) {
        auto& subscribers = entry.subscribers;
        subscribers.erase(std::remove_if(subscribers.begin(), subscribers.end(),
            [=](const Subscriber& s) { return s.client == client; }), subscribers.end());
    };
    if (active_) unsubscribe(*active_);
    // Discard obsolete queued work while preserving shared requests and explicit prefetches.
    const auto queuedCount = queue_.size();
    for (auto queued = queue_.begin(); queued != queue_.end();) {
        const auto entry = entries_.find(*queued);
        unsubscribe(entry->second);
        if (entry->second.subscribers.empty() && !entry->second.keepWithoutSubscribers) {
            if (entry->second.retryAfter == Clock::time_point::min()) entries_.erase(entry);
            else entry->second.pending = false;
            queued = queue_.erase(queued);
        } else {
            ++queued;
        }
    }
    if (queue_.size() != queuedCount) ready_.notify_one();
    if (queue_.empty() && !active_) idle_.notify_all();
}

void AsyncImageCache::Trim() {
    while (residentBytes_ > byteBudget_ || entries_.size() > 512) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (!it->second.pending && (oldest == entries_.end() || it->second.lastUsed < oldest->second.lastUsed)) oldest = it;
        }
        if (oldest == entries_.end()) break;
        if (oldest->second.image) residentBytes_ -= oldest->second.image->pixels.size() * sizeof(std::uint32_t);
        entries_.erase(oldest);
    }
}

void AsyncImageCache::Run() {
    struct CodecSession {
        ULONG_PTR token = 0;
        bool Start() {
            if (token != 0) return true;
            Gdiplus::GdiplusStartupInput input;
            return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
        }
        ~CodecSession() { if (token != 0) Gdiplus::GdiplusShutdown(token); }
    } codec;
    for (;;) {
        ImageDecodeRequest request;
        std::wstring key;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                if (stopping_) return;
                const auto now = Clock::now();
                auto nextRetry = Clock::time_point::max();
                const auto queued = std::find_if(queue_.begin(), queue_.end(), [&](const auto& candidate) {
                    const auto deadline = entries_.at(candidate).retryAfter;
                    nextRetry = std::min(nextRetry, deadline);
                    return deadline <= now;
                });
                if (queued != queue_.end()) {
                    key = std::move(*queued);
                    queue_.erase(queued);
                    active_ = &entries_.at(key);
                    request = active_->request;
                    break;
                }
                if (queue_.empty()) ready_.wait(lock);
                else ready_.wait_until(lock, nextRetry);
            }
        }
        std::shared_ptr<DecodedImage> image;
        try {
            if (decoder_) image = decoder_(request);
            else if (codec.Start()) image = Decode(request);
        } catch (...) { }
        // Self-eviction after notification would make the next paint decode the same image again.
        const bool oversized = image && image->pixels.size() > byteBudget_ / sizeof(std::uint32_t);
        if (oversized) image.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) return;
            auto& entry = *active_;
            active_ = nullptr;
            // A new subscriber can still join an in-flight decode after the previous one cancels.
            // Only discard unclaimed successes. Keep the normal retry and negative-cache rules.
            if (image && entry.subscribers.empty() && !entry.keepWithoutSubscribers) {
                entries_.erase(key);
            } else {
                entry.image = std::move(image);
                entry.pending = false;
                if (entry.image) {
                    residentBytes_ += entry.image->pixels.size() * sizeof(std::uint32_t);
                    if (!entry.subscribers.empty()) entry.lastUsed = ++clock_;
                } else if (oversized || entry.retryAfter != Clock::time_point::min()) {
                    entry.terminalFailure = true;
                } else {
                    entry.retryAfter = Clock::now() + retryDelay_;
                    // Only active subscriptions get an automatic second attempt, without a failure repaint.
                    entry.keepWithoutSubscribers = false;
                    if (!entry.subscribers.empty()) QueueDecode(key);
                }
                // A missing image is already shown as a placeholder; do not start a repaint loop
                // even if cache pressure later evicts its negative entry.
                if (entry.image || oversized) {
                    // Posting under this lock makes Cancel a barrier against future posts.
                    for (const auto& subscriber : entry.subscribers)
                        ::PostMessageW(subscriber.window, kAsyncImageReadyMessage, subscriber.client, 0);
                }
                if (entry.image || entry.terminalFailure) entry.subscribers.clear();
                Trim();
            }
            if (queue_.empty()) idle_.notify_all();
        }
    }
}

void AsyncImageCache::WaitForIdle() {
    std::unique_lock<std::mutex> lock(mutex_);
    idle_.wait(lock, [this] { return queue_.empty() && !active_; });
}
size_t AsyncImageCache::ResidentBytes() const { std::lock_guard<std::mutex> lock(mutex_); return residentBytes_; }

} // namespace winclipboardx
