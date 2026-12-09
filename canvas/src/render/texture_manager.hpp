#pragma once

#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>
#include "vk_mem_alloc.h"

#include "util/types.hpp"
#include "render/image_atlas.hpp"
#include "render/imported_dmabuf.hpp"

class RenderDevice;

struct TextureHandle {
  VkImageView view;
  uint32_t id;
  /// Sub-rect to sample. Full [0,1] unless the texture was packed into an
  /// atlas page, in which case `view` is the page and this is its cell.
  vec2 uv0{0.f, 0.f};
  vec2 uv1{1.f, 1.f};
  bool isValid() const { return view != VK_NULL_HANDLE && id != 0; }
  bool operator!=(const TextureHandle& other) const {
    return view != other.view || id != other.id;
  }
};

class TextureManager {
private:
    struct TextureData {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        std::string path;
        uint32_t refCount = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t id = 0;
        uint64_t bytes = 0;
        uint64_t lastUsed = 0;
        bool dormant = false;
        /// False for external views we do not own — a view created elsewhere
        /// and registered here only so draw lists can name it.
        bool ownsImage = true;
        /// Asked to go rather than to go dormant — see `discardTexture`. Kept
        /// as a flag because "it can go" and "nothing is looking at it any
        /// more" are different moments: a frost snapshot is dead the instant a
        /// newer one exists, but the window's last drawn frame still names it
        /// until that window draws again.
        bool discard = false;
        /// Set when the pixels live in an atlas page rather than an image of
        /// their own — then `image`/`allocation` are null and releasing means
        /// returning the cell, not destroying anything.
        bool atlased = false;
        uint32_t atlasPage = 0;
        uint32_t atlasSlot = 0;
        vec2 uv0{0.f, 0.f};
        vec2 uv1{1.f, 1.f};
        /// Submission mark past which nothing can still be sampling this
        /// texture's contents — see `noteSampled`. Zero means nothing has
        /// drawn it yet, which is trivially safe to overwrite.
        uint64_t sampledBefore = 0;
        /// Whether the view was built with the alpha channel forced to one.
        /// A refresh from a source that disagrees needs a different view, so
        /// it cannot reuse this image.
        bool opaqueAlpha = false;
    };

    /// An atlas cell whose entry is gone but whose pixels a frame already
    /// submitted may still sample.
    ///
    /// Unlike a standalone image this cannot go to `destroyImageDeferred`:
    /// nothing is destroyed, the cell is *reused*, and reuse overwrites those
    /// pixels in place. So the slot is held back and returned only once the
    /// device's retire clock passes `queuedAt` — the same contract, on the same
    /// clock, without the stall that blocking on every fence would cost.
    struct PendingSlot {
        uint32_t page = 0;
        uint32_t slot = 0;
        uint64_t queuedAt = 0;
    };

    std::unordered_map<std::string, std::unique_ptr<TextureData>> textures_;
    std::unordered_map<uint32_t, TextureData*> textureById_;
    RenderDevice* device_ = nullptr;
    uint32_t nextId_ = 1; // Start from 1, 0 means invalid
    ImageAtlas atlas_;
    mutable std::mutex mutex_;

    /// Built by `prepareTexture`, not yet adopted: an image no frame has seen.
    struct PreparedTexture {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0;
        uint32_t height = 0;
    };
    std::unordered_map<std::string, PreparedTexture> prepared_;
    /// Keys a thread is building right now, so a second does not build twice.
    std::unordered_set<std::string> preparing_;
    void destroyPreparedLocked(PreparedTexture& prepared);

    /// A frost blit submitted without waiting for it — see
    /// `submitAsyncBlitLocked`. Everything here lives until `fence` signals.
    struct PendingBlit {
        VkFence fence = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore wait = VK_NULL_HANDLE;    // the capture's writes
        VkSemaphore signal = VK_NULL_HANDLE;  // exported to the capture as a read
        VkImage target = VK_NULL_HANDLE;
        std::unique_ptr<canvas::ImportedDmabuf> source;
    };
    /// Taken after `mutex_` where both are held, never before it.
    std::mutex blitMutex_;
    VkCommandPool blitPool_ = VK_NULL_HANDLE;
    std::vector<PendingBlit> pendingBlits_;
    std::unordered_map<const void *, std::unordered_set<uint32_t>> windowTextures_;
    std::unordered_map<uint32_t, uint32_t> windowUsers_;
    /// Textures a refresh replaced while a window's current draw list still
    /// named them — see `supersedeLocked`. Out of `textures_`, so no key
    /// reaches them and no budget weighs them, but still in `textureById_`,
    /// so a window that redraws the list it already has draws them.
    std::vector<std::unique_ptr<TextureData>> superseded_;
    std::vector<PendingSlot> pendingSlots_;
    uint64_t useCounter_ = 0;
    /// Standalone images this cache owns. Atlased entries are deliberately not
    /// counted: their pixels live in pages already reported as `atlasBytes`,
    /// and adding both counts the same memory twice.
    uint64_t imageBytes_ = 0;
    /// The subset of `imageBytes_` at refcount zero — held on a bet that the
    /// key comes back, and the only part of the cache that can be reclaimed on
    /// demand.
    uint64_t dormantBytes_ = 0;
    /// The most this will hold speculatively, when there is room for it.
    uint64_t dormantBudgetBytes_ = 256ull * 1024ull * 1024ull;
    /// Whether a bet on a key coming back is worth making at all right now.
    ///
    /// False while something else on this GPU wants the memory more than a
    /// cache does — a fullscreen game being scanned out, where the desktop is
    /// not being composited and nothing can revive an entry until it is. The
    /// dormant allowance is zero for as long as it holds, which costs nothing
    /// but a re-decode of whatever is shown next.
    bool speculating_ = true;
    /// The ceiling for standalone images altogether, in use and dormant.
    ///
    /// What a budget can and cannot do here is not symmetric, and the
    /// asymmetry is the design. A dormant entry is one nobody is pointing at,
    /// so it can go the moment the number says so. An entry in *use* is a
    /// texture id a client is drawing with this frame: freeing it is a
    /// use-after-free in someone else's process, and there is no protocol for
    /// asking a client to give one back. So this governs the total by making
    /// the speculative half give ground — the dormant allowance is whatever is
    /// left under this after the in-use set is counted, and reaches zero
    /// before the total does.
    ///
    /// Twice the dormant budget, so a light desktop behaves exactly as it did:
    /// nothing changes until the in-use set is already as large as everything
    /// the cache would hold on spec. Past that the speculative set shrinks one
    /// byte per byte in use, and past the whole figure `warnLiveOverBudget`
    /// says so, because that is the point where nothing is left to reclaim and
    /// the only remaining lever is whichever client is asking.
    ///
    /// Atlased entries are deliberately outside it, like `imageBytes_`: their
    /// pixels are in pages bounded by slot pressure instead, and one number
    /// governing two scarcities would serve neither.
    uint64_t imageBudgetBytes_ = 512ull * 1024ull * 1024ull;
    /// Said once per crossing, not once per texture.
    bool liveOverBudgetWarned_ = false;
    /// Atlased entries at refcount zero, still holding their cells.
    uint32_t dormantSlots_ = 0;
    uint64_t cacheHits_ = 0;
    uint64_t evictions_ = 0;
    /// Newest mark the device's retire clock has passed — every submission
    /// numbered below it has finished. Fed by `collectGarbage`, read by
    /// `refreshDmabufTexture`.
    uint64_t lastRetired_ = 0;
    void *surfaceResolverCtx_ = nullptr;
    int (*surfaceResolver_)(void *, uint32_t, uint32_t) = nullptr;

    /// Atlas eviction runs on slot pressure, never on the byte budget.
    ///
    /// A cell is at most `ImageAtlas::largestCell()²·4` — 256 KiB — and there
    /// are only `capacitySlots()` of them, so every cell in the atlas dormant
    /// at once is still an order of magnitude under a sane byte budget.
    /// Waiting for bytes would mean the atlas fills, `add()` starts refusing,
    /// and every further image silently becomes a standalone texture of its
    /// own. Slots are the scarce resource here; bytes are not — and a slot
    /// means the same thing in every size class, which is why one number
    /// still governs all of them.
    static constexpr uint32_t kSlotHighWaterPct = 90;
    static constexpr uint32_t kSlotLowWaterPct = 75;

public:
    struct CacheStats {
        /// Standalone owned images; excludes atlas pages, see `atlasBytes`.
        uint64_t imageBytes = 0;
        /// The part of `imageBytes` something is currently pointing at, and so
        /// the part no budget can reclaim.
        uint64_t liveBytes = 0;
        uint64_t imageBudgetBytes = 0;
        uint64_t dormantBytes = 0;
        /// The configured ceiling for the speculative set.
        uint64_t dormantBudgetBytes = 0;
        /// What that ceiling actually comes to once the in-use set is counted
        /// against `imageBudgetBytes` — the number eviction is run against.
        uint64_t dormantAllowanceBytes = 0;
        /// Whether the allowance above is a squeeze or a stand-down — the two
        /// look identical at zero and have nothing else in common.
        bool speculating = true;
        uint64_t atlasBytes = 0;
        /// Dormant entries revived without a decode or an upload.
        uint64_t cacheHits = 0;
        uint64_t evictions = 0;
        uint32_t textures = 0;
        uint32_t pinnedTextures = 0;
        uint32_t atlasSlotsUsed = 0;
        uint32_t atlasSlotsCapacity = 0;
        uint32_t dormantSlots = 0;
        uint32_t pendingSlots = 0;
    };
    // Singleton access
    static TextureManager& getInstance() {
        static TextureManager instance;
        return instance;
    }

    void initialize(RenderDevice& device);
    void cleanUp();

    // Load texture from file
    TextureHandle loadTexture(const std::string& path);

    /// Uploads already-decoded RGBA8 pixels under `key`.
    ///
    /// Split from `loadTexture` so decoding — the slow, purely-CPU half — can
    /// run on a worker while only this half, which touches Vulkan, stays on
    /// the thread that owns the device.
    TextureHandle uploadTexture(const std::string& key, const uint8_t* rgba,
                                uint32_t width, uint32_t height);

    /// Builds the texture `uploadTexture(key, …)` would, on the calling
    /// thread, and holds it unseen until that call adopts it.
    ///
    /// The whole cost of a big upload — the copy into staging, the copy to
    /// the GPU, the mip chain — was paid inside `uploadTexture`, which runs
    /// on the thread that draws: a 12-megapixel photo held every window on
    /// the desktop for 30–65 ms, an SVG drawn large for 300. Here it is paid
    /// by whoever decoded, and the adoption is a map insert. Nothing draws a
    /// prepared texture, so nothing has to wait for it.
    ///
    /// Callable from any thread: the device's one-shot commands and the queue
    /// carry their own locks, and this holds `mutex_` only to look and to
    /// file. False when there is nothing to do — the key is already resident
    /// or being prepared, or the image will go into the atlas, which is cheap
    /// enough to stay where it is. Follow with `dropPrepared(key)` once the
    /// upload has had its chance to adopt, so one it never made is freed.
    bool prepareTexture(const std::string& key, const uint8_t* rgba,
                        uint32_t width, uint32_t height);
    /// Frees what `prepareTexture` built under `key` and nobody adopted.
    void dropPrepared(const std::string& key);

    /// GPU-side crop of a dma-buf another driver wrote. Same cache contract
    /// as `uploadTexture`, without a host copy: the importer blits `x,y,w,h`
    /// into an `R8G8B8A8_UNORM` sampled image. Invalid handle on failure.
    TextureHandle importDmabufTexture(const std::string &key,
                                      const canvas::DmabufImport &src,
                                      int32_t x, int32_t y, uint32_t w,
                                      uint32_t h, uint32_t maxSide = 0);

    /// The same import, for a caller that will do it again and again with the
    /// same name — a backdrop frost plate, recaptured up to thirty times a
    /// second for as long as anything moves behind the window.
    ///
    /// `importDmabufTexture` cannot serve that: it is a *cache*, so a second
    /// call under a name it already holds returns the pixels from the first
    /// one. Recapturing therefore meant a new name every time, and a new name
    /// meant a new full-window image every time — measured at 1.4 million
    /// allocate-and-destroy cycles of a 4.8 MiB image on a session that had
    /// been up a week, which is the entire texture cache's eviction count.
    ///
    /// So this one overwrites instead. The image, its id and its view all
    /// survive, which is what makes it invisible to everything downstream: a
    /// draw list names the same texture id, and the descriptor set built from
    /// it points at the same view.
    ///
    /// Overwriting is only safe once nothing is still sampling what is there,
    /// and that is what `noteSampled` and the device's retire clock are for.
    /// The two are a pair: a caller that draws with the returned id and never
    /// says so leaves the stamp at zero, and every capture then reads as safe
    /// whether it is or not.
    /// When the answer is no — a frame that named it is still running, the
    /// crop changed size, the alpha swizzle changed — the entry is replaced
    /// the way it always was, which is correct and merely costs what every
    /// capture used to. Same contract as `pendingSlots_`, which holds an atlas
    /// cell back for exactly the same reason.
    ///
    /// Holds **one** reference for the life of the name, not one per call: the
    /// caller captures under the same key thousands of times and releases it
    /// once, so a reference per capture would be a count that never reaches
    /// zero and an image that is never freed.
    ///
    /// `async`, when given, is the queue whatever samples the result submits
    /// on. The overwrite is then submitted there without the CPU waiting —
    /// neither for the producer to finish writing (the submit waits for its
    /// fence on the GPU) nor for the blit (the producer is told when our read
    /// is done through a fence on its buffer, and the next frame on that
    /// queue runs after the blit by submission order). Without it, or where
    /// the device cannot pass fences as sync_files, both waits are on the CPU
    /// as before. The frost plate is the caller: a capture per frosted window
    /// per frame, and waiting for each was 13–40 ms of the compositor's frame
    /// with four to eight frosted terminals repainting.
    struct BlitQueue {
        VkQueue queue = VK_NULL_HANDLE;
        std::mutex *mutex = nullptr;
    };
    TextureHandle refreshDmabufTexture(const std::string &key,
                                       const canvas::DmabufImport &src,
                                       int32_t x, int32_t y, uint32_t w,
                                       uint32_t h,
                                       const BlitQueue *async = nullptr);

    /// `refreshDmabufTexture` from an import the caller keeps.
    ///
    /// For a producer that writes the same few buffers over and over — a
    /// video player's — where importing per frame would be a
    /// `vkAllocateMemory` per frame for memory that never changes. No wait:
    /// the caller has already been told the producer finished. Null
    /// `imported` fails the way a failed import does.
    TextureHandle refreshFromImported(const std::string &key,
                                      const canvas::ImportedDmabuf *imported,
                                      int32_t x, int32_t y, uint32_t w,
                                      uint32_t h);

    /// `noteSampled` for everything a window's draw list names, with the
    /// submission index that frame claimed.
    ///
    /// The compositor knows which textures its own frost plate samples and
    /// says so; a *client's* draw list names whatever it likes, and only the
    /// window replaying it knows. Without this a refreshed texture a client
    /// draws — a video frame — reads as never sampled, and is overwritten
    /// under the frame that is sampling it.
    void noteWindowSampled(const void *window, uint64_t submission);

    /// "A frame that samples this texture has been submitted."
    ///
    /// Stamps the texture with the mark every later submission will exceed, so
    /// `refreshDmabufTexture` can tell when the last reader has retired.
    /// Called *after* the submit, never before: the point of the mark is that
    /// every submission recorded from here on is one that cannot name what the
    /// texture held.
    void noteSampled(uint32_t textureId);

    /// How a compositor-side draw list names another surface as a texture.
    ///
    /// Installed by the compositor (`CanvasRenderer`). `surfaceId` is a
    /// `SubscribeWindows` id; `maxSide` is the longest dest edge (0 = native).
    /// Returns a TextureManager id, or 0. Called from replay, so it must not
    /// start a frame of its own.
    using SurfaceResolver = int (*)(void *ctx, uint32_t surfaceId,
                                    uint32_t maxSide);
    void setSurfaceResolver(void *ctx, SurfaceResolver fn);
    int resolveSurfaceTexture(uint32_t surfaceId, uint32_t maxSide);

    /// True if `key` is already resident, so a caller can skip decoding.
    ///
    /// Only a hint — the entry can be evicted before the caller acts on it.
    /// Anything that wants to *use* the result wants `reviveTexture`, which
    /// takes the reference under the same lock as the lookup.
    bool hasTexture(const std::string& key) const;

    /// Whether to hold anything on spec, and reclaim it all now if not.
    ///
    /// For the caller that knows the GPU is wanted for something better than a
    /// bet — the compositor turns this off while a client is being scanned out
    /// directly, because a fullscreen game is the one situation where the
    /// desktop's cache is both certainly idle and certainly in the way. Safe
    /// at any moment: a dormant entry is by definition one nothing holds a
    /// handle to, so this can only cost a decode, never a texture somebody is
    /// drawing with.
    void setSpeculationAllowed(bool allowed);

    /// Takes a reference on `key` if it is resident, reviving it if dormant.
    ///
    /// The atomic form of "is it there? then load it". `loadTexture` cannot
    /// serve that: on a miss it falls through to treating the key as a file
    /// path, which for a content-hash key is a spurious decode attempt and for
    /// a real path is worse — a full-resolution load that ignores the size cap
    /// the caller decoded to. Returns an invalid handle if `key` is absent.
    TextureHandle reviveTexture(const std::string& key);

    // Register a view created elsewhere. No image is allocated and none is
    // freed on unload; this only gives an existing view an id.
    TextureHandle registerTexture(const std::string& name, VkImageView imageView, 
                                  uint32_t width = 0, uint32_t height = 0);
    
    // Unload texture (decreases ref count)
    void unloadTexture(const std::string& path);
    void unloadTexture(uint32_t textureId);

    /// Drops `key` outright once its last reference goes, instead of parking it
    /// in the dormant set.
    ///
    /// For an entry nothing can ever ask for again. The dormant set is a bet
    /// that a key will come back — reopening a window, scrolling a list of
    /// covers back up — and it is a good bet for a path or a content hash. It is
    /// no bet at all for a key with a *generation counter* in it: the
    /// compositor's frost snapshots are `frost:<surface>:<n>` and its Alt+Tab
    /// posters `poster:<gen>:<surface>:<side>`, where the counter only goes
    /// up, so every release parks a texture that is provably dead. Ten frosts
    /// is 79 MiB the byte budget will not reclaim until it notices 256 — and
    /// the posters simply fill the 256, at a few megabytes per window per
    /// Alt+Tab, for a cache that can never hit.
    ///
    /// Still deferred, not immediate: a submitted frame may be sampling it, so
    /// this goes through `destroyImageDeferred` like every other release.
    void discardTexture(const std::string& key);

    /// Pins every texture named by a window's latest complete draw list.
    /// Client registrations are ownership; these are retained-frame safety
    /// references, so an idle sibling window cannot lose pixels when another
    /// window advances the client-side cache.
    void updateWindowTextureReferences(
        const void *window, const std::unordered_set<uint32_t> &textureIds);
    void removeWindowTextureReferences(const void *window);
    
    // Get texture view by ID
    VkImageView getTextureView(uint32_t textureId) const;
    
    // Get texture dimensions
    std::pair<uint32_t, uint32_t> getTextureDimensions(uint32_t textureId) const;

    /// Sub-rect for a texture id — full [0,1] for a standalone image, the cell
    /// for an atlased one. Callers must pass this to the renderer instead of
    /// assuming the whole view.
    void getTextureUV(uint32_t textureId, vec2 &uv0, vec2 &uv1) const;

    /// Atlas used for images small enough to pack. Exposed so the app can
    /// report occupancy; adding entries goes through `loadTexture`.
    ImageAtlas &atlas() { return atlas_; }
    const ImageAtlas &atlas() const { return atlas_; }
    CacheStats cacheStats() const;

    /// One cache entry, for a report that has to say *which* pictures are
    /// resident rather than only how many megabytes they add up to.
    ///
    /// The key is the answer to "why is this still here": a path names a file
    /// something asked for, a content hash names bytes a client uploaded, and a
    /// `surface:` key names another window being sampled as a texture.
    struct Entry {
        std::string key;
        uint64_t bytes = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mipLevels = 1;
        uint32_t refCount = 0;
        /// Retained-frame pins from `updateWindowTextureReferences`, i.e. the
        /// windows whose last draw list still names it.
        uint32_t windowPins = 0;
        bool atlased = false;
        /// At refcount zero: kept only in case it is asked for again, and what
        /// the dormant budget governs.
        bool dormant = false;
        /// A registered external view — no memory of ours at all.
        bool external = false;
        /// `useCounter_` when it was last taken, so a reader can see LRU order.
        uint64_t lastUsed = 0;
    };

    /// Every resident entry, largest first. Debug tooling; takes the cache lock.
    std::vector<Entry> entries() const;

    /// Returns atlas cells whose last possible reader has retired.
    ///
    /// `retiredSubmission` is the mark from `RenderDevice::collectGarbage`, and
    /// this must be called *after* that returns, not from within it: eviction
    /// reaches `destroyImageDeferred` while holding `mutex_`, so taking
    /// `mutex_` underneath the device's `sharedStateMutex_` would close an
    /// ABBA cycle.
    void collectGarbage(uint64_t retiredSubmission);

private:
    /// `refreshFromImported`, with the frost path's async option. `owner`
    /// holds the import and is moved from when a blit is left pending.
    TextureHandle refreshImported(
        const std::string &key, const canvas::ImportedDmabuf *imported,
        int32_t x, int32_t y, uint32_t w, uint32_t h, const BlitQueue *async,
        std::unique_ptr<canvas::ImportedDmabuf> *owner);
    /// Submits the overwrite of `image` and returns without waiting. False
    /// when it could not, in which case nothing was submitted and `source` is
    /// still the caller's.
    bool submitAsyncBlit(const BlitQueue &queue,
                         std::unique_ptr<canvas::ImportedDmabuf> &source,
                         int32_t x, int32_t y, uint32_t w, uint32_t h,
                         VkImage image);
    /// Frees what finished blits held; with `waitAll`, waits for all first.
    void reapBlitsLocked(bool waitAll);
    /// Waits for every pending blit into `image`. Before `image` is freed.
    void waitBlitsInto(VkImage image);
    void destroyBlitPoolLocked();

    using TextureIter =
        std::unordered_map<std::string, std::unique_ptr<TextureData>>::iterator;

    void unloadLocked(TextureIter it);
    /// Records a newly resident standalone image and lets the dormant set give
    /// ground for it.
    ///
    /// Every path that grows `imageBytes_` goes through here, because growth is
    /// exactly when reclaiming matters and the release paths are the only place
    /// it used to happen — so a session that only ever loaded images watched
    /// the cache grow past its budget with nothing ever asking it not to.
    void chargeImageBytesLocked(uint64_t bytes);
    /// `imageBytes_` minus the dormant part: what is being pointed at.
    uint64_t liveBytesLocked() const;
    /// How much the dormant set may hold right now.
    uint64_t dormantAllowanceLocked() const;
    void warnIfLiveOverBudgetLocked();
    void markDormantLocked(TextureData &data);
    void reviveLocked(TextureData &data);
    /// Dormant, unpinned entries of one kind, least-recently-used first.
    std::vector<TextureData *> dormantVictimsLocked(bool atlased) const;
    void evictDormantLocked();
    /// Erases every discarded entry nothing is looking at any more.
    void sweepDiscardedLocked();
    /// Takes `it` out from under its key for a replacement. Erased at once
    /// unless a window's current draw list names it; then kept, under its id,
    /// until none does.
    void supersedeLocked(TextureIter it);
    /// Frees every superseded texture no window's draw list names any more.
    void sweepSupersededLocked();
    void evictAtlasSlotsLocked();
    void eraseByPointerLocked(TextureData *data);
    void eraseTextureLocked(TextureIter it);
    TextureManager() = default;
    ~TextureManager() = default;
    TextureManager(const TextureManager&) = delete;
    TextureManager& operator=(const TextureManager&) = delete;
};
