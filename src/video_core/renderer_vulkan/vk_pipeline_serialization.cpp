// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = 9u;
static constexpr u32 ShaderMetaVersion = 6u;
static constexpr u32 PipelineKeyVersion = 3u;
} // namespace Serialization

namespace Vulkan {

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);

    spec.Deserialize(ar);
    info.Deserialize(ar);
    return true;
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar,
                                        std::vector<ComputePipelineLoad>& loads) {
    infos.fill(nullptr);
    modules.fill(nullptr);
    fetch_shader = nullptr;

    compute_key.Deserialize(ar);

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return false;
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0)) {
        return false;
    }

    if (!compute_pipelines.try_emplace(compute_key).second) {
        LOG_WARNING(Render_Vulkan, "Duplicate compute pipeline in the cache, skipping");
        return false;
    }

    ComputePipelineLoad load{};
    load.key = compute_key;
    load.info = infos[0];
    load.module = modules[0];
    load.sdata = std::move(sdata);
    loads.push_back(std::move(load));

    infos.fill(nullptr);
    modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar,
                                         std::vector<GraphicsPipelineLoad>& loads) {
    infos.fill(nullptr);
    modules.fill(nullptr);
    fetch_shader = nullptr;

    graphics_key.Deserialize(ar);

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return false;
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx)) {
            return false;
        }
    }

    if (!graphics_pipelines.try_emplace(graphics_key).second) {
        LOG_WARNING(Render_Vulkan, "Duplicate graphics pipeline in the cache, skipping");
        return false;
    }

    GraphicsPipelineLoad load{};
    load.key = graphics_key;
    std::ranges::copy(infos, load.infos.begin());
    std::ranges::copy(modules, load.modules.begin());
    if (fetch_shader) {
        load.fetch_shader = *fetch_shader;
        load.has_fetch_shader = true;
    }
    load.sdata = std::move(sdata);
    loads.push_back(std::move(load));

    infos.fill(nullptr);
    modules.fill(nullptr);
    fetch_shader = nullptr;

    return true;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage) {
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, spec, perm_idx)) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.empty()) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    vk::ShaderModule module{};

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    infos[stage] = &it_pgm.value()->info;
    modules[stage] = module;
    if (auto& fetch = it_pgm.value()->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }

    return true;
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    Storage::DataBase::Instance().Open();

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (!profile_data.empty()) {
        Shader::Profile cached_profile{};
        if (profile_data.size() == sizeof(cached_profile)) {
            std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
        }
        if (profile_data.size() != sizeof(cached_profile) || cached_profile != profile) {
            LOG_WARNING(
                Render,
                "Pipeline cache isn't compatible with current system. Rebuilding the cache");
            Storage::DataBase::Instance().Reset();
            profile_data.clear();
        }
    }
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return;
    }
    u32 num_pipelines{};
    u32 num_total_pipelines{};

    std::vector<GraphicsPipelineLoad> graphics_loads;
    std::vector<ComputePipelineLoad> compute_loads;

    const auto parse_start = std::chrono::steady_clock::now();

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar, compute_loads);
            } else {
                result = LoadGraphicsPipeline(ar, graphics_loads);
            }

            if (result) {
                ++num_pipelines;
            }
        });

    const auto parse_end = std::chrono::steady_clock::now();
    LOG_INFO(Render, "Preloaded {} pipelines in {} ms", num_pipelines,
             std::chrono::duration_cast<std::chrono::milliseconds>(parse_end - parse_start)
                 .count());
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();

    const auto create_start = std::chrono::steady_clock::now();
    CreatePipelines(graphics_loads, compute_loads);
    const auto create_end = std::chrono::steady_clock::now();
    LOG_INFO(Render, "Created {} pipelines in {} ms",
             graphics_loads.size() + compute_loads.size(),
             std::chrono::duration_cast<std::chrono::milliseconds>(create_end - create_start)
                 .count());
}

void PipelineCache::CreatePipelines(std::vector<GraphicsPipelineLoad>& graphics_loads,
                                    std::vector<ComputePipelineLoad>& compute_loads) {
    const size_t total = graphics_loads.size() + compute_loads.size();
    if (total == 0) {
        return;
    }

    const vk::Device device = instance.GetDevice();

    // A pipeline cache must not be used by more than one thread at a time, so every worker gets
    // its own cache seeded with the same initial data. They are merged back after the workers
    // finish so the saved cache still contains everything.
    const u32 max_workers = std::max(1u, std::thread::hardware_concurrency());
    const u32 worker_count =
        static_cast<u32>(std::min<size_t>({max_workers, total, size_t{16}}));

    std::vector<vk::UniquePipelineCache> extra_caches;
    extra_caches.reserve(worker_count - 1);
    for (u32 i = 1; i < worker_count; ++i) {
        vk::PipelineCacheCreateInfo cache_info{};
        if (!driver_cache_initial_data.empty()) {
            cache_info.initialDataSize = driver_cache_initial_data.size();
            cache_info.pInitialData = driver_cache_initial_data.data();
        }
        auto [result, cache] = device.createPipelineCacheUnique(cache_info);
        if (result != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "Failed to create a worker pipeline cache: {}",
                        vk::to_string(result));
            break;
        }
        extra_caches.push_back(std::move(cache));
    }

    std::vector<vk::PipelineCache> caches;
    caches.reserve(1 + extra_caches.size());
    caches.push_back(*pipeline_cache);
    for (const auto& cache : extra_caches) {
        caches.push_back(*cache);
    }

    std::vector<std::unique_ptr<GraphicsPipeline>> graphics_results(graphics_loads.size());
    std::vector<std::unique_ptr<ComputePipeline>> compute_results(compute_loads.size());
    std::atomic<size_t> next{0};

    const auto worker = [&](vk::PipelineCache cache) {
        for (;;) {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= total) {
                break;
            }
            if (index < graphics_loads.size()) {
                auto& load = graphics_loads[index];
                graphics_results[index] = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, load.key, cache, load.infos,
                    runtime_infos, load.has_fetch_shader ? &load.fetch_shader : nullptr,
                    load.modules, load.sdata, true);
            } else {
                const size_t compute_index = index - graphics_loads.size();
                auto& load = compute_loads[compute_index];
                compute_results[compute_index] = std::make_unique<ComputePipeline>(
                    instance, scheduler, desc_heap, profile, cache, load.key, *load.info,
                    load.module, load.sdata, true);
            }
        }
    };

    if (caches.size() == 1) {
        worker(caches[0]);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(caches.size());
        for (const auto cache : caches) {
            threads.emplace_back(worker, cache);
        }
        for (auto& thread : threads) {
            thread.join();
        }
    }

    if (!extra_caches.empty()) {
        std::vector<vk::PipelineCache> sources;
        sources.reserve(extra_caches.size());
        for (const auto& cache : extra_caches) {
            sources.push_back(*cache);
        }
        const vk::Result merge_result = device.mergePipelineCaches(*pipeline_cache, sources);
        if (merge_result != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "Failed to merge the worker pipeline caches: {}",
                        vk::to_string(merge_result));
        }
    }

    for (size_t i = 0; i < graphics_loads.size(); ++i) {
        const auto it = graphics_pipelines.find(graphics_loads[i].key);
        ASSERT(it != graphics_pipelines.end());
        it.value() = std::move(graphics_results[i]);
    }
    for (size_t i = 0; i < compute_loads.size(); ++i) {
        const auto it = compute_pipelines.find(compute_loads[i].key);
        ASSERT(it != compute_pipelines.end());
        it.value() = std::move(compute_results[i]);
    }
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (!fetch_shader_data.Empty()) {
        spec.Write(sizeof(fetch_shader_data));
        fetch_shader_data.Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};

    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    spec.Read(bits);
    bitset = std::bitset<MaxStageResources>(bits);

    u64 fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size) {
        Gcn::FetchShaderData fetch_data;
        fetch_data.Deserialize(ar);
        fetch_shader_data = fetch_data;
    }

    spec.Read(vs_attribs);
    spec.Read(buffers);
    spec.Read(images);
    spec.Read(fmasks);
    spec.Read(samplers);

    return true;
}

} // namespace Shader
