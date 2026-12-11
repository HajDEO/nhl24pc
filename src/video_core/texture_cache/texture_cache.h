// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <shared_mutex>
#include <vector>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <boost/icl/interval_set.hpp>

#include "common/lru_cache.h"
#include "common/multi_level_page_table.h"
#include "common/slot_vector.h"
#include "shader_recompiler/resource.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/perf_counters.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/texture_cache/tile_manager.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {
class Runtime;
}

namespace VideoCore {

class BufferCache;
class PageManager;

class TextureCache {
    static constexpr s64 DEFAULT_PRESSURE_GC_MEMORY = 1_GB + 512_MB;
    static constexpr s64 DEFAULT_CRITICAL_GC_MEMORY = 3_GB;
    static constexpr s64 TARGET_GC_THRESHOLD = 8_GB;
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;

    struct BucketEntry {
        u32 key;
        u32 size;
        ImageId id;

        bool Overlaps(VAddr addr, size_t size) const noexcept {
            const VAddr base = Address();
            return base < (addr + size) && addr < (base + this->size);
        }

        VAddr Address() const noexcept {
            return VAddr(key) << 8;
        }
    };

    struct alignas(64) Bucket {
        SmallVector<BucketEntry, 4, u32> entries;
    };
    static_assert(sizeof(Bucket) == 64);

    struct Traits {
        using Entry = Bucket;
        static constexpr size_t ADDRESS_SPACE_BITS = 40;
        static constexpr size_t L1_BITS = 10;
        static constexpr size_t PAGE_BITS = 18;
        static constexpr bool NULL_CHECK = true;
    };
    using PageTable = Common::MultiLevelPageTable<Traits>;

public:
    enum class BindingType : u32 {
        Texture,
        Storage,
        RenderTarget,
        DepthTarget,
        VideoOut,
    };

    struct ImageDesc {
        ImageInfo info;
        ImageViewInfo view_info;
        BindingType type{BindingType::Texture};

        ImageDesc() = default;
        ImageDesc(const AmdGpu::Image& image, const Shader::ImageResource& desc)
            : info{image, desc}, view_info{image, desc},
              type{desc.is_written ? BindingType::Storage : BindingType::Texture} {}
        ImageDesc(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint)
            : info{buffer, hint}, view_info{buffer}, type{BindingType::RenderTarget} {}
        ImageDesc(const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
                  AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint,
                  bool write_buffer = false)
            : info{buffer, view.NumSlices(), htile_address, hint, write_buffer},
              view_info{buffer, view, ctl}, type{BindingType::DepthTarget} {}
        ImageDesc(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address)
            : info{group, cpu_address}, type{BindingType::VideoOut} {}
    };
    static_assert(std::is_trivially_destructible_v<ImageDesc>);

public:
    TextureCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                 Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool, BufferCache& buffer_cache,
                 PageManager& tracker);
    ~TextureCache();

    TileManager& GetTileManager() noexcept {
        return tile_manager;
    }

    /// Invalidates any image in the logical page range.
    /// from_cp: the write comes from the command processor (WRITE_DATA executed by the GPU
    /// thread between draws, e.g. glyph cache pages); such images are re-uploaded at their
    /// next use like any CPU write, but are never promoted to the per-frame streamed upload.
    void InvalidateMemory(VAddr addr, size_t size, bool from_cp = false);

    /// nhlport: (host bytes held by images, live image count) for the diagnostic log.
    std::pair<u64, u64> GetDiagUsage() const {
        return {total_used_memory, VideoCore::Perf::tc_images.load(std::memory_order_relaxed)};
    }

    /// Marks an image as dirty if it exists at the provided address.
    void InvalidateMemoryFromGPU(VAddr address, size_t max_size);

    /// Evicts any images that overlap the unmapped range.
    void UnmapMemory(VAddr cpu_addr, size_t size);

    /// Schedules a copy of pending images for download back to CPU memory.
    void ProcessDownloadImages();

    /// Retrieves the image handle of the image with the provided attributes.
    [[nodiscard]] ImageId FindImage(ImageDesc& desc, bool exact_fmt = false);

    /// Retrieves image whose address matches provided
    [[nodiscard]] ImageId FindImageFromRange(VAddr address, size_t size, bool ensure_valid = true);

    /// Retrieves an image view with the properties of the specified image id.
    [[nodiscard]] ImageView& FindTexture(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the render target with specified properties
    [[nodiscard]] ImageView& FindRenderTarget(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the depth target with specified properties
    [[nodiscard]] ImageView& FindDepthTarget(ImageId image_id, const ImageDesc& desc);

    /// Updates image contents if it was modified by CPU.
    /// nhlport: write mip 0 / layer 0 of a colour image to captures/img_<addr>_<w>x<h>_<fmt>_f<frame>.raw
    void DumpImage(ImageId image_id);

    void UpdateImage(ImageId image_id) {
        Image& image = slot_images[image_id];
        TouchImage(image);
        if (image.streamed) {
            // nhlport: CPU-streamed texture (e.g. a software-decoded 960x540 R8 plane written by
            // several Job threads every frame): re-protecting it after every write fault cost
            // ~40 page faults per frame. Upload it once per frame unconditionally instead.
            const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
            if (image.streamed_refresh_frame != frame) {
                image.streamed_refresh_frame = frame;
                image.flags |= ImageFlagBits::CpuDirty;
                image.guest_memory_stale = false;
            }
        } else {
            TrackImage(image_id);
        }
        RefreshImage(image);
    }

    /// Resolves overlap between existing cache image and pending merged image
    [[nodiscard]] std::tuple<ImageId, int, int> ResolveOverlap(const ImageInfo& info,
                                                               BindingType binding,
                                                               ImageId cache_img_id,
                                                               ImageId merged_image_id);

    /// Resolves depth overlap and either re-creates the image or returns existing one
    [[nodiscard]] ImageId ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                              ImageId cache_img_id);

    /// Creates a new image with provided image info and copies subresources from image_id
    [[nodiscard]] ImageId ExpandImage(const ImageInfo& info, ImageId image_id);

    /// Reuploads image contents.
    void RefreshImage(Image& image);

    /// Retrieves the sampler that matches the provided S# descriptor.
    [[nodiscard]] vk::Sampler GetSampler(const AmdGpu::Sampler& sampler,
                                         AmdGpu::BorderColorBuffer border_color_base,
                                         bool is_depth);

    /// Retrieves the image with the specified id.
    [[nodiscard]] Image& GetImage(ImageId id) {
        auto& image = slot_images[id];
        TouchImage(image);
        return image;
    }

    /// Retrieves the image view with the specified id.
    [[nodiscard]] ImageView& GetImageView(ImageId id) {
        return slot_image_views[id];
    }

    /// Get the associated depth stencil image if it is still valid.
    ImageId GetAssociatedDepth(Image& image) {
        if (!image.depth_id) {
            return {};
        }
        if (slot_images.IsAllocated(image.depth_id)) {
            auto& depth_image = slot_images[image.depth_id];
            if (depth_image.image_uid == image.depth_uid &&
                depth_image.flags & ImageFlagBits::Registered) {
                return image.depth_id;
            }
        }
        // The linked depth image is no longer valid, disassociate it.
        image.DisassociateDepth();
        return {};
    }

    enum class MetaType {
        CMask,
        FMask,
        HTile,
    };

    /// Returns meta type if the specified address is a metadata surface.
    std::optional<MetaType> IsMeta(VAddr address) const {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.type;
        }
        return std::nullopt;
    }

    /// nhlport: human-readable description of a metadata surface for the diagnostic log.
    std::string DescribeMeta(VAddr address) const {
        const auto it = surface_metas.find(address);
        if (it == surface_metas.end()) {
            return "unknown metadata";
        }
        const auto& m = it->second;
        return fmt::format("{} of {} (refs {}, clear mask {:#x}, read by shaders {})",
                           m.type == MetaType::CMask   ? "CMASK"
                           : m.type == MetaType::HTile ? "HTILE"
                                                       : "FMASK",
                           m.owner.empty() ? "unknown image" : m.owner, m.refs,
                           static_cast<u32>(m.clear_mask), m.shader_read);
    }

    /// nhlport: a shader read this metadata surface as a buffer (NHL 24 derives its UI coverage
    /// mask from the CMASK of the UI target; the emulator hands out "fully expanded" instead of
    /// the per-tile "written since the fast clear" state). Kept for the diagnostic log and
    /// Rasterizer::ColorClearValue; the address is remembered outside the entry so it survives
    /// the entry being erased with its last owner and recreated later.
    void MarkMetaShaderRead(VAddr address) {
        meta_shader_read.insert(address);
        if (auto it = surface_metas.find(address); it != surface_metas.end()) {
            it->second.shader_read = true;
        }
    }
    bool IsMetaShaderRead(VAddr address) const {
        return address != 0 && meta_shader_read.contains(address);
    }

    /// Returns true if a slice of the specified metadata surface has been cleared.
    bool IsMetaCleared(VAddr address, u32 slice) const {
        const auto& it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.clear_mask & (1u << slice);
        }
        return false;
    }

    /// Clears all slices of the specified metadata surface.
    bool ClearMeta(VAddr address) {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            it->second.clear_mask = u32(-1);
            return true;
        }
        return false;
    }

    /// Updates the state of a slice of the specified metadata surface.
    bool TouchMeta(VAddr address, u32 slice, bool is_clear) {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            if (is_clear) {
                it->second.clear_mask |= 1u << slice;
            } else {
                it->second.clear_mask &= ~(1u << slice);
            }
            return true;
        }
        return false;
    }

    /// Runs the garbage collector.
    void RunGarbageCollector();

    template <typename Func>
    void ForEachImageInRegion(VAddr cpu_addr, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        const u64 first_page = cpu_addr >> Traits::PAGE_BITS;
        ForEachPage(cpu_addr, size, [this, first_page, cpu_addr, size, func](u64 page) {
            const auto it = page_table.find(page);
            if (it == nullptr) {
                if constexpr (BOOL_BREAK) {
                    return false;
                } else {
                    return;
                }
            }
            for (const auto& entry : it->entries) {
                const u64 base_page = entry.Address() >> Traits::PAGE_BITS;
                if (page != std::max(first_page, base_page)) {
                    continue;
                }
                if (!entry.Overlaps(cpu_addr, size)) {
                    continue;
                }
                Image& image = slot_images[entry.id];
                if constexpr (BOOL_BREAK) {
                    if (func(entry.id, image)) {
                        return true;
                    }
                } else {
                    func(entry.id, image);
                }
            }
            if constexpr (BOOL_BREAK) {
                return false;
            }
        });
    }

    template <typename Func>
    void ForEachImageWithAddress(VAddr cpu_addr, Func&& func) {
        const auto it = page_table.find(cpu_addr >> Traits::PAGE_BITS);
        if (it == nullptr) {
            return;
        }
        const u32 key = u32(cpu_addr >> 8);
        for (const auto& entry : it->entries) {
            if (entry.key == key) {
                func(entry.id, slot_images[entry.id]);
            }
        }
    }

private:
    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachPage(PAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> Traits::PAGE_BITS;
        for (u64 page = addr >> Traits::PAGE_BITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    /// Copies image memory back to CPU.
    void DownloadImageMemory(ImageId image_id, bool sync = false);

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageId image_id);
    void UntrackImageHead(ImageId image_id);
    void UntrackImageTail(ImageId image_id);

    void MarkAsMaybeDirty(ImageId image_id, Image& image);

    /// Removes the image and any views/surface metas that reference it.
    void DeleteImage(ImageId image_id);

    /// Touch the image in the LRU cache.
    void TouchImage(Image& image) {
        image_lru_cache.Touch(image, gc_tick);
    }

    /// Removes image from the cache and schedules it for deletion.
    void FreeImage(ImageId image_id) {
        RememberStaleMemory(slot_images[image_id]);
        {
            std::scoped_lock lk{slot_images[image_id].mutex};
            UntrackImage(image_id);
        }
        UnregisterImage(image_id);
        DeleteImage(image_id);
    }

    /// Records the memory of an image as stale when its newest data is on the GPU.
    void RememberStaleMemory(Image& image);

    /// Drops the pages of a written range from the stale memory record.
    void ForgetStaleMemory(VAddr address, size_t size);

    /// Bytes of the range that are in the stale memory record.
    size_t StaleBytes(VAddr address, size_t size);

    /// Marks a new image over stale memory for a zero fill, or for an upload that zeroes the
    /// stale bytes when only part of its memory is stale.
    void MarkIfGuestMemoryStale(Image& image);

    void GarbageCollectImages();
    void GarbageCollectSamplers();

    /// Remembers an image left alive beside a newer image at the same address.
    void NoteStaleAlias(ImageId image_id);

    /// Frees remembered aliases that went idle after a newer image took over their address.
    void CollectStaleAliases();

private:
    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    AmdGpu::Liverpool* liverpool;
    BufferCache& buffer_cache;
    PageManager& tracker;
    PageTable page_table;
    Common::SlotVector<Image> slot_images;
    /// Images registered or unregistered so far; a lookup result is reused only while it holds.
    u64 image_set_generation{1};
    struct ExactMatch {
        VAddr guest_address{};
        u64 guest_size{};
        Extent3D size{};
        vk::Format pixel_format{};
        AmdGpu::ImageType type{};
        bool exact_fmt{};
        u64 generation{};
        ImageId image_id{};
    };
    /// Recent lookups that had a single exact match, so repeated binds can skip the region walk.
    std::array<ExactMatch, 1024> exact_matches{};
    Common::SlotVector<ImageView> slot_image_views;
    Common::SlotVector<Sampler> slot_samplers;
    BlitHelper blit_helper;
    TileManager tile_manager;
    absl::flat_hash_map<u64, SamplerId> samplers;
    absl::flat_hash_set<ImageId> download_images;
    std::mutex stale_aliases_mutex;
    absl::flat_hash_set<ImageId> stale_aliases;
    u64 total_used_memory = 0;
    u64 trigger_gc_memory = 0;
    u64 pressure_gc_memory = 0;
    u64 critical_gc_memory = 0;
    u64 total_used_samplers = 0;
    u64 trigger_gc_samplers = 0;
    u64 pressure_gc_samplers = 0;
    u64 critical_gc_samplers = 0;
    u64 gc_tick = 0;
    Common::LRUCache<Image> image_lru_cache;
    Common::LRUCache<Sampler> sampler_lru_cache;
    const bool readback_linear_images;
    std::mutex download_images_mutex;
    /// nhlport: guest memory that is behind images whose newest data is on the GPU, and the
    /// whole pages of it that stay write-watched so any write removes them from the record.
    boost::icl::interval_set<VAddr> stale_bytes;
    boost::icl::interval_set<VAddr> stale_pages;
    std::shared_mutex stale_memory_mutex;
    struct MetaDataInfo {
        MetaType type;
        s32 clear_mask = -1;
        u32 refs = 0; ///< nhlport: images linked to this metadata surface
        bool shader_read = false; ///< nhlport: a shader reads this surface (coverage masks)
        std::string owner;        ///< nhlport: last image linked (diagnostics)
    };

    /// nhlport: link an image to a metadata surface. The entry is created on first use (all
    /// slices cleared, like upstream) and shared by every image that names the same address;
    /// its clear state survives the deletion of any one of them. Every image counts once per
    /// metadata type (image.meta_links), so refs == number of live images linked to the entry
    /// and the entry goes away with the last of them (NHLPORT_META_ERASE=1: with the first).
    void LinkMeta(Image& image, MetaType type, VAddr address, s32 initial_clear_mask = -1);
    void UnlinkMeta(Image& image, MetaType type);
    void UnlinkMeta(VAddr address);
    static VAddr& MetaLink(Image& image, MetaType type);
    absl::flat_hash_map<VAddr, MetaDataInfo> surface_metas;
    absl::flat_hash_set<VAddr> meta_shader_read; ///< nhlport: see MarkMetaShaderRead

    /// nhlport: NHL 24 builds its mip chains level by level (each downsample pass binds the
    /// texture with one more mip), which upstream handles by re-creating the image for every
    /// level. Remember the deepest chain seen per (address, mip-0 size, format) and create the
    /// image with that depth straight away.
    struct MipMemoKey {
        VAddr address;
        u32 width;
        u32 height;
        vk::Format format;
        bool operator==(const MipMemoKey&) const = default;
        template <typename H>
        friend H AbslHashValue(H h, const MipMemoKey& k) {
            return H::combine(std::move(h), k.address, k.width, k.height, static_cast<u32>(k.format));
        }
    };
    absl::flat_hash_map<MipMemoKey, u32> mip_memo;

    void RememberMips(const ImageInfo& info);
    void ApplyRememberedMips(ImageInfo& info) const;
};

} // namespace VideoCore
