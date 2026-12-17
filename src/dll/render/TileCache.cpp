#include "render/TileCache.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <span>
#include <format>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <windows.h>

#include "core/Guard.hpp"
#include "imgui.h"
#include "render/NeighborRenderer.hpp"
#include "render/TileLru.hpp"
#include "store/WebpCodec.hpp"
#include "utils/Logger.h"
#include "utils/Settings.h"

namespace
{
    constexpr size_t kMaxRequests = 256;          // more than one 4K screen of tiles
    constexpr size_t kMaxPrefetchRequests = 128;  // prefetches stop here so visible tiles always fit
    constexpr int kDecodeBuffers = 16;            // decoded tiles waiting for upload, 1 MB each
    // Decode threads (below normal priority). A WebP tile takes a few ms to read and decode; a
    // 4K screen holds 50 to 60 of them.
    constexpr int kMaxWorkers = 3;
    constexpr int kMaxTileEdge = 2048;
    constexpr size_t kDefaultTileBytes = 512 * 512 * 4;
    constexpr int kMaxUploadAttempts = 3;
    // Address space the cache leaves to the game, for example for the next city load. The same
    // room the region render wants before it opens a city (kMinFreeMB in RegionBatchRenderer.cpp).
    constexpr uint64_t kMinFreeBytes = 640ull * 1024 * 1024;

    // Worker thread. Decodes directly to premultiplied RGBA (bilinear filtering needs premultiplied
    // colours, or the colours under transparent pixels bleed into edges). rgba keeps its storage
    // between tiles, so decoding allocates nothing in steady state.
    bool DecodeTile(const std::span<const uint8_t> data, std::vector<uint8_t>& rgba, int& w, int& h)
    {
        if (rgba.size() < kDefaultTileBytes) {
            rgba.resize(kDefaultTileBytes);
        }
        if (WebpCodec::DecodePremulInto(data, rgba.data(), static_cast<int>(rgba.size()), w, h)) {
            return true;
        }
        // DecodePremulInto sets w and h when the buffer is too small. Grow it once and try again.
        if (w <= 0 || h <= 0 || w > kMaxTileEdge || h > kMaxTileEdge ||
            static_cast<size_t>(w) * h * 4 <= rgba.size()) {
            return false;
        }
        rgba.resize(static_cast<size_t>(w) * h * 4);
        return WebpCodec::DecodePremulInto(data, rgba.data(), static_cast<int>(rgba.size()), w, h);
    }

    bool IsPowerOfTwo(const int v) { return v > 0 && (v & (v - 1)) == 0; }

    // The texture, plus the copy that cIGZImGuiService::CreateTexture keeps (before API 6).
    size_t TextureBytes(const int w, const int h, const bool copied)
    {
        return static_cast<size_t>(w) * h * 4 * (copied ? 2 : 1);
    }

    TileCache* sInstance = nullptr;
}

struct TileCache::Impl
{
    struct Request
    {
        TileKey key;
        uint32_t epoch = 0;
    };
    struct Done
    {
        TileKey key;
        int buffer = -1;  // index into buffers, -1 when the tile could not be read or decoded
        int w = 0, h = 0;
        int attempts = 0;
    };

    struct PendingEntry
    {
        uint64_t stamp = 0;  // pass that asked
        bool prefetch = false;
    };

    // Game thread only.
    bool initialized = false;
    bool cityActive = false;
    bool pumpQueued = false;
    bool serviceCopies = true;  // SC4RenderServices before API 6 has no CreateTextureNoCopy
    TileLru<TileTexture> lru;
    std::unordered_map<TileKey, PendingEntry, TileKeyHash, TileKeyEqual> pending;
    std::unordered_set<TileKey, TileKeyHash, TileKeyEqual> missing;
    std::function<void(const TileKey&)> onReady;
    uint64_t passStamp = 1;
    uint32_t deviceGeneration = 0;
    uint32_t settingsRevision = 0;
    uint64_t hits = 0, misses = 0, uploads = 0, evictions = 0, failures = 0, overBudget = 0, queueDrops = 0;
    bool loggedOverBudget = false, loggedNotPowerOfTwo = false, loggedCreateFailed = false, loggedDecodeFailed = false,
         loggedLowMemory = false;

    // Shared with the workers, guarded by mutex.
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    uint32_t epoch = 0;
    std::vector<Request> requests;  // newest at the back, the workers take the newest first
    std::vector<Done> done;
    std::vector<int> freeBuffers;

    // A buffer belongs to the worker while it decodes and to the game thread while its Done
    // item waits for upload.
    std::array<std::vector<uint8_t>, kDecodeBuffers> buffers;
    std::vector<std::thread> workers;

    void ReleaseBuffer(const int buffer)
    {
        if (buffer < 0) {
            return;
        }
        {
            std::lock_guard lock(mutex);
            freeBuffers.push_back(buffer);
        }
        wake.notify_one();
    }
};

TileCache::TileCache() : impl_(std::make_unique<Impl>()) {}
TileCache::~TileCache() { StopWorker_(); }

bool TileCache::Initialize(const ModuleContext& ctx)
{
    ctx_ = ctx;
    if (!ctx_.imgui || !ctx_.settings || !ctx_.tileStore) {
        LOG_WARN("Tile cache: not active, it needs the ImGui service of SC4RenderServices for its textures");
        return false;
    }
    Impl& s = *impl_;
    s.requests.reserve(kMaxRequests + 1);
    s.done.reserve(kMaxRequests);
    s.freeBuffers.reserve(kDecodeBuffers);
    for (int i = 0; i < kDecodeBuffers; ++i) {
        s.freeBuffers.push_back(i);
    }
    s.deviceGeneration = ctx_.imgui->GetDeviceGeneration();
    s.settingsRevision = ctx_.settings->Revision();
    s.serviceCopies = ctx_.imgui->GetApiVersion() < 6;
    s.lru.SetBudget(static_cast<size_t>(ctx_.settings->tileCacheMB) * 1024 * 1024);
    s.initialized = true;
    sInstance = this;
    LOG_INFO("Tile cache: ready, limit {} MB", ctx_.settings->tileCacheMB);
    if (s.serviceCopies) {
        LOG_WARN("Tile cache: SC4RenderServices.dll is older than this plugin needs. It keeps a copy of every "
                 "tile, so each tile takes twice the memory. Install the SC4RenderServices.dll that came with "
                 "this plugin.");
    }
    return true;
}

void TileCache::Shutdown()
{
    StopWorker_();
    if (impl_->initialized) {
        Clear();
    }
    impl_->initialized = false;
    impl_->onReady = nullptr;
    if (sInstance == this) {
        sInstance = nullptr;
    }
}

void TileCache::OnCityInit()
{
    impl_->cityActive = true;
    StartWorker_();
}

void TileCache::OnCityShutdown()
{
    impl_->cityActive = false;
    StopWorker_();
    Clear();
    // 16 MB that the next city load can use. The workers are stopped, so no buffer is in use.
    for (std::vector<uint8_t>& buffer : impl_->buffers) {
        std::vector<uint8_t>().swap(buffer);
    }
}

void TileCache::StartWorker_()
{
    Impl& s = *impl_;
    if (!s.initialized || !s.workers.empty()) {
        return;
    }
    s.stop = false;
    const int count = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 1, 1, kMaxWorkers);
    for (int i = 0; i < count; ++i) {
        s.workers.emplace_back([this] { WorkerMain_(); });
    }
}

void TileCache::StopWorker_()
{
    Impl& s = *impl_;
    if (s.workers.empty()) {
        return;
    }
    {
        std::lock_guard lock(s.mutex);
        s.stop = true;
    }
    s.wake.notify_all();
    for (std::thread& worker : s.workers) {
        worker.join();
    }
    s.workers.clear();
}

void TileCache::WorkerMain_()
{
    Impl& s = *impl_;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<uint8_t> fileBytes;  // this worker's, kept between tiles

    std::unique_lock lock(s.mutex);
    for (;;) {
        // Back-pressure: no decode without a free buffer.
        s.wake.wait(lock, [&] { return s.stop || (!s.requests.empty() && !s.freeBuffers.empty()); });
        if (s.stop) {
            return;
        }
        Impl::Request request = std::move(s.requests.back());
        s.requests.pop_back();
        int buffer = s.freeBuffers.back();
        s.freeBuffers.pop_back();
        lock.unlock();

        int w = 0, h = 0;
        bool ok = false;
        try {
            std::vector<uint8_t>& rgba = s.buffers[buffer];
            ok = ctx_.tileStore->ReadTile(request.key, fileBytes) &&
                 DecodeTile(std::span<const uint8_t>(fileBytes), rgba, w, h) && w > 0 && h > 0 &&
                 w <= kMaxTileEdge && h <= kMaxTileEdge && rgba.size() >= static_cast<size_t>(w) * h * 4;
        }
        catch (const std::exception&) {
            ok = false;
        }

        lock.lock();
        if (!ok || request.epoch != s.epoch) {
            s.freeBuffers.push_back(buffer);
            buffer = -1;
        }
        if (request.epoch == s.epoch) {
            s.done.push_back({std::move(request.key), buffer, w, h, 0});
        }
    }
}

const TileTexture* TileCache::Acquire(const TileKey& key)
{
    Impl& s = *impl_;
    if (!s.initialized || !s.cityActive) {
        return nullptr;
    }
    if (const TileTexture* texture = s.lru.Find(key, s.passStamp)) {
        ++s.hits;
        return texture;
    }
    if (s.missing.contains(key)) {
        return nullptr;
    }
    ++s.misses;
    if (const auto it = s.pending.find(key); it != s.pending.end()) {
        if (it->second.prefetch) {
            // Promote a prefetched tile that scrolled on screen to normal priority.
            it->second.prefetch = false;
            it->second.stamp = s.passStamp;
            std::lock_guard lock(s.mutex);
            const auto reqIt = std::find_if(s.requests.begin(), s.requests.end(),
                                            [&](const Impl::Request& r) { return TileKeyEqual{}(r.key, key); });
            if (reqIt != s.requests.end() && reqIt + 1 != s.requests.end()) {
                Impl::Request promoted = std::move(*reqIt);
                s.requests.erase(reqIt);
                s.requests.push_back(std::move(promoted));
            }
        }
        return nullptr;
    }

    Impl::Request request{key, 0};
    std::optional<TileKey> dropped;
    {
        std::lock_guard lock(s.mutex);
        request.epoch = s.epoch;
        if (s.requests.size() >= kMaxRequests) {
            // The oldest request is the one most likely off screen by now. Forget it.
            dropped = std::move(s.requests.front().key);
            s.requests.erase(s.requests.begin());
            ++s.queueDrops;
        }
        s.requests.push_back(std::move(request));
    }
    s.wake.notify_one();
    if (dropped) {
        const auto droppedIt = s.pending.find(*dropped);
        const bool wasPrefetch = droppedIt != s.pending.end() && droppedIt->second.prefetch;
        if (droppedIt != s.pending.end()) {
            s.pending.erase(droppedIt);
        }
        // The backing store keeps its spot empty until that area is drawn again. The renderer
        // redraws it when it is on screen, and that draw asks again.
        if (!wasPrefetch && s.onReady) {
            s.onReady(*dropped);
        }
    }
    s.pending.emplace(key, Impl::PendingEntry{s.passStamp, false});
    PumpUploads();
    return nullptr;
}

void TileCache::Prefetch(const TileKey& key)
{
    Impl& s = *impl_;
    if (!s.initialized || !s.cityActive) {
        return;
    }
    const uint64_t prefetchStamp = s.passStamp > 0 ? s.passStamp - 1 : 0;
    if (s.lru.Find(key, prefetchStamp) != nullptr || s.missing.contains(key) || s.pending.contains(key)) {
        return;
    }

    bool queued = false;
    {
        std::lock_guard lock(s.mutex);
        if (s.requests.size() < kMaxPrefetchRequests) {
            // Workers pop from the back (LIFO), so inserting at the front ensures visible tiles
            // queued by Acquire always decode first.
            s.requests.insert(s.requests.begin(), Impl::Request{key, s.epoch});
            queued = true;
        }
    }
    if (!queued) {
        return;
    }
    s.wake.notify_one();
    s.pending.emplace(key, Impl::PendingEntry{s.passStamp, true});
    PumpUploads();
}

const TileTexture* TileCache::Peek(const TileKey& key)
{
    Impl& s = *impl_;
    if (!s.initialized || !s.cityActive) {
        return nullptr;
    }
    return s.lru.Find(key, s.passStamp);
}

void TileCache::DropQueued()
{
    Impl& s = *impl_;
    if (!s.initialized) {
        return;
    }
    {
        std::lock_guard lock(s.mutex);
        ++s.epoch;  // the tile being decoded right now is dropped when it finishes
        s.requests.clear();
        for (const Impl::Done& d : s.done) {
            if (d.buffer >= 0) {
                s.freeBuffers.push_back(d.buffer);
            }
        }
        s.done.clear();
    }
    s.wake.notify_one();
    s.pending.clear();
}

void TileCache::BeginDrawPass()
{
    if (impl_->initialized) {
        CheckDeviceAndSettings_();
        ++impl_->passStamp;
    }
}

uint32_t TileCache::DriverTexture(const TileTexture& texture) const
{
    return impl_->initialized
               ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx_.imgui->GetTextureID(texture.texture)))
               : 0;
}

size_t TileCache::PendingCount() const { return impl_->pending.size(); }

void TileCache::PumpUploads()
{
    Impl& s = *impl_;
    if (!s.initialized || s.pumpQueued || s.pending.empty()) {
        return;
    }
    // cIGZImGuiService creates driver textures only inside its frame, so the work runs there.
    s.pumpQueued = ctx_.imgui->QueueRender(&TileCache::PumpThunk_, nullptr);
}

void TileCache::PumpThunk_(void*)
{
    if (sInstance) {
        Guarded("Tile cache: the texture upload", [] { sInstance->PumpInFrame_(); });
    }
}

void TileCache::PumpInFrame_()
{
    Impl& s = *impl_;
    s.pumpQueued = false;
    if (!s.initialized) {
        return;
    }
    CheckDeviceAndSettings_();

    // With less than kMinFreeBytes of address space free, the cache stops growing and new tiles
    // only replace older ones. Checked once per frame, so the uploads of one frame can pass it.
    const size_t limit = static_cast<size_t>(ctx_.settings->tileCacheMB) * 1024 * 1024;
    size_t budget = limit;
    if (MEMORYSTATUSEX memory{sizeof(memory)}; GlobalMemoryStatusEx(&memory)) {
        const uint64_t room = memory.ullAvailVirtual > kMinFreeBytes ? memory.ullAvailVirtual - kMinFreeBytes : 0;
        budget = static_cast<size_t>(std::min<uint64_t>(limit, s.lru.Bytes() + room));
    }
    s.lru.SetBudget(budget);

    const int maxTiles = std::max(1, ctx_.settings->uploadTilesPerFrame);
    const auto maxTime = std::chrono::milliseconds(std::max(1, ctx_.settings->uploadMsPerFrame));
    const auto start = std::chrono::steady_clock::now();
    auto release = [&](TileTexture& texture) {
        ctx_.imgui->ReleaseTexture(texture.texture);
        ++s.evictions;
    };

    for (int uploaded = 0; uploaded < maxTiles && std::chrono::steady_clock::now() - start < maxTime;) {
        Impl::Done d;
        {
            std::lock_guard lock(s.mutex);
            if (s.done.empty()) {
                break;
            }
            d = std::move(s.done.front());
            s.done.erase(s.done.begin());
        }

        const auto pendingIt = s.pending.find(d.key);
        if (pendingIt == s.pending.end()) {
            s.ReleaseBuffer(d.buffer);  // dropped from the queue in the meantime
            continue;
        }
        const uint64_t requestStamp = pendingIt->second.stamp;
        const bool isPrefetch = pendingIt->second.prefetch;

        if (d.buffer < 0) {
            s.pending.erase(pendingIt);
            s.missing.insert(d.key);
            ++s.failures;
            if (!s.loggedDecodeFailed) {
                s.loggedDecodeFailed = true;
                LOG_WARN("Tile cache: could not read or decode tile {} r{}z{} {}_{}. It is skipped until the "
                         "renders are reloaded. Later failures are not logged.",
                         d.key.cityKey, d.key.rotation, d.key.zoom, d.key.tx, d.key.ty);
            }
            continue;
        }

        if (!IsPowerOfTwo(d.w) || !IsPowerOfTwo(d.h)) {
            // The built-in DirectX driver pads other sizes and the draw context does not
            // know the padding.
            s.pending.erase(pendingIt);
            s.missing.insert(d.key);
            ++s.failures;
            s.ReleaseBuffer(d.buffer);
            if (!s.loggedNotPowerOfTwo) {
                s.loggedNotPowerOfTwo = true;
                LOG_WARN("Tile cache: tile size {}x{} is not a power of two. Such tiles are not shown.", d.w, d.h);
            }
            continue;
        }

        if (!s.lru.MakeRoom(TextureBytes(d.w, d.h, s.serviceCopies), requestStamp, release)) {
            // Everything drawn since the tile was asked for fills the cache. Drop the tile.
            s.pending.erase(pendingIt);
            s.ReleaseBuffer(d.buffer);
            if (isPrefetch) {
                continue;
            }
            ++s.overBudget;
            if (requestStamp < s.passStamp && s.onReady) {
                // Asked for in an older pass (a fast scroll): the renderer redraws its spot and
                // that draw asks again, protecting less. Asked for in the latest pass: the view
                // does not fit the cache, asking again would loop.
                // ponytail: can still repeat while other passes keep coming and the view is over
                // budget; the warning below tells the player to raise TileCacheMB.
                s.onReady(d.key);
            }
            if (budget < limit) {
                if (!s.loggedLowMemory) {
                    s.loggedLowMemory = true;
                    LOG_WARN("Tile cache: the game has less than {} MB of address space left. Some neighbor tiles "
                             "are not shown, so that the game keeps room to load cities.",
                             kMinFreeBytes / (1024 * 1024));
                }
            }
            else if (!s.loggedOverBudget) {
                s.loggedOverBudget = true;
                LOG_WARN("Tile cache: the limit of {} MB is too small for this view. Some neighbor tiles are "
                         "not shown. Raise TileCacheMB.",
                         s.lru.Budget() / (1024 * 1024));
            }
            continue;
        }

        ImGuiTextureDesc desc{};
        desc.width = static_cast<uint32_t>(d.w);
        desc.height = static_cast<uint32_t>(d.h);
        desc.pixels = s.buffers[d.buffer].data();
        TileTexture texture{s.serviceCopies ? ctx_.imgui->CreateTexture(desc) : ctx_.imgui->CreateTextureNoCopy(desc),
                            d.w, d.h};
        // After CreateTexture, this call makes the driver texture: the real upload.
        const bool created = texture.texture.id != 0 && ctx_.imgui->GetTextureID(texture.texture) != nullptr;
        if (!created) {
            if (texture.texture.id != 0) {
                ctx_.imgui->ReleaseTexture(texture.texture);
            }
            if (++d.attempts < kMaxUploadAttempts) {
                // Device lost or not ready. Keep the pixels and try on a later frame.
                std::lock_guard lock(s.mutex);
                s.done.insert(s.done.begin(), std::move(d));
                break;
            }
            s.pending.erase(pendingIt);
            s.missing.insert(d.key);
            ++s.failures;
            s.ReleaseBuffer(d.buffer);
            if (!s.loggedCreateFailed) {
                s.loggedCreateFailed = true;
                LOG_WARN("Tile cache: the graphics driver did not create a {}x{} texture. The tile is skipped.",
                         d.w, d.h);
            }
            continue;
        }

        // Prefetched tiles get a stamp just below requestStamp so visible tiles from this pass
        // can evict them if the budget is tight, while older tiles still go first.
        const uint64_t insertStamp = isPrefetch && requestStamp > 0 ? requestStamp - 1 : requestStamp;
        s.lru.Insert(d.key, texture, TextureBytes(d.w, d.h, s.serviceCopies), insertStamp);
        s.pending.erase(pendingIt);
        s.ReleaseBuffer(d.buffer);
        ++s.uploads;
        ++uploaded;
        if (s.onReady) {
            s.onReady(d.key);
        }
    }

    PumpUploads();  // again next frame while tiles are on their way
}

void TileCache::CheckDeviceAndSettings_()
{
    Impl& s = *impl_;
    const uint32_t generation = ctx_.imgui->GetDeviceGeneration();
    if (generation != s.deviceGeneration) {
        s.deviceGeneration = generation;
        LOG_INFO("Tile cache: the graphics device was reset, dropping {} tile textures", s.lru.Count());
        Clear();
    }
    if (ctx_.settings->Revision() != s.settingsRevision) {
        s.settingsRevision = ctx_.settings->Revision();
        SetBudget(static_cast<size_t>(ctx_.settings->tileCacheMB) * 1024 * 1024);
    }
}

void TileCache::SetBudget(const size_t bytes)
{
    Impl& s = *impl_;
    s.lru.SetBudget(bytes);
    if (s.initialized) {
        s.lru.MakeRoom(0, UINT64_MAX, [&](TileTexture& texture) {
            ctx_.imgui->ReleaseTexture(texture.texture);
            ++s.evictions;
        });
    }
}

void TileCache::Clear()
{
    Impl& s = *impl_;
    {
        std::lock_guard lock(s.mutex);
        ++s.epoch;  // the tile being decoded right now is dropped when it finishes
        s.requests.clear();
        for (const Impl::Done& d : s.done) {
            if (d.buffer >= 0) {
                s.freeBuffers.push_back(d.buffer);
            }
        }
        s.done.clear();
    }
    s.wake.notify_one();
    s.pending.clear();
    s.missing.clear();
    s.lru.Clear([&](TileTexture& texture) {
        if (ctx_.imgui) {
            ctx_.imgui->ReleaseTexture(texture.texture);
        }
    });
}

void TileCache::SetOnTileReady(std::function<void(const TileKey&)> callback)
{
    impl_->onReady = std::move(callback);
}

std::string TileCache::StatsText() const
{
    const Impl& s = *impl_;
    size_t waitingDecode = 0, waitingUpload = 0, freeBuffers = 0;
    {
        std::lock_guard lock(impl_->mutex);
        waitingDecode = s.requests.size();
        waitingUpload = s.done.size();
        freeBuffers = s.freeBuffers.size();
    }
    return std::format("tiles={} hits={} misses={} decode={} upload={} pending={} free={} workers={} uploaded={} "
                       "failed={} missing={} overBudget={} queueDrops={} pass={}",
                       s.lru.Count(), s.hits, s.misses, waitingDecode, waitingUpload, s.pending.size(), freeBuffers,
                       s.workers.size(), s.uploads, s.failures, s.missing.size(), s.overBudget, s.queueDrops,
                       s.passStamp);
}

void TileCache::DrawPanelSection()
{
    Impl& s = *impl_;
    size_t waitingDecode = 0, waitingUpload = 0;
    {
        std::lock_guard lock(s.mutex);
        waitingDecode = s.requests.size();
        waitingUpload = s.done.size();
    }
    constexpr double kMB = 1024.0 * 1024.0;
    ImGui::Text("Textures: %zu", s.lru.Count());
    ImGui::Text("Memory: %.1f of %.0f MB", static_cast<double>(s.lru.Bytes()) / kMB,
                static_cast<double>(s.lru.Budget()) / kMB);
    if (s.serviceCopies && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Each tile counts twice. This SC4RenderServices keeps a copy of every texture.");
    }
    const uint64_t lookups = s.hits + s.misses;
    ImGui::Text("Hit rate: %.1f %% of %llu lookups", lookups ? 100.0 * static_cast<double>(s.hits) / lookups : 0.0,
                static_cast<unsigned long long>(lookups));
    ImGui::Text("Waiting: %zu to decode, %zu to upload, %zu in total", waitingDecode, waitingUpload,
                s.pending.size());
    ImGui::Text("Uploaded: %llu. Evicted: %llu. Failed: %llu. Missing: %zu",
                static_cast<unsigned long long>(s.uploads), static_cast<unsigned long long>(s.evictions),
                static_cast<unsigned long long>(s.failures), s.missing.size());
    if (s.overBudget || s.queueDrops) {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "Dropped: %llu over the memory limit, %llu from a full queue",
                           static_cast<unsigned long long>(s.overBudget),
                           static_cast<unsigned long long>(s.queueDrops));
    }
    if (ImGui::Button("Reload all tiles")) {
        Clear();
        if (ctx_.neighborRenderer) {
            ctx_.neighborRenderer->InvalidateAll();
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Drop every tile texture and read the renders from disk again.");
    }
}
