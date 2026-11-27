// Text-only PreviewWindow host. Never start the image-cache worker in a Python-loaded DLL:
// joining a background thread at DLL teardown is unsafe. No image access is part of P37.
#include "ui/PreviewWindow.h"
#include <atomic>
#include <stdexcept>

namespace winclipboardx {
AsyncImageCache::AsyncImageCache(size_t bytes, Decoder, std::chrono::milliseconds delay)
    : byteBudget_(bytes), retryDelay_(delay) {}
AsyncImageCache::~AsyncImageCache() = default;
AsyncImageCache& AsyncImageCache::Shared() { static AsyncImageCache cache; return cache; }
ULONG_PTR AsyncImageCache::NewClientId() { static std::atomic<ULONG_PTR> next{0}; return ++next; }
void AsyncImageCache::Cancel(ULONG_PTR) {} // No requests exist in this host.
std::shared_ptr<const DecodedImage> AsyncImageCache::Request(const ImageDecodeRequest&, HWND, ULONG_PTR) {
    throw std::logic_error("P37 text only");
}
void DecodedImage::Draw(HDC, const RECT&) const { throw std::logic_error("P37 text only"); }
PreviewMetrics ThumbnailWorker::ClampForPreview(int, int, int, int) { throw std::logic_error("P37 text only"); }
}
