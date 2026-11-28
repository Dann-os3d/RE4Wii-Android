#include "pipeline.hpp"

#include "../webgpu/gpu.hpp"
#include "gx_fmt.hpp"
#include "shader_info.hpp"
#include "vertex_loader.hpp"
#include "tracy/Tracy.hpp"

#include <condition_variable>
#include <cstdlib>
#include <list>
#include <memory>
#include <mutex>

#include <absl/container/flat_hash_map.h>

namespace aurora::gx {
static Module Log("aurora::gx");

namespace {
struct ShaderConfigHash {
  size_t operator()(const ShaderConfig& config) const noexcept { return static_cast<size_t>(xxh3_hash(config)); }
};

// Ported from Aurora cf31258/54f9704: cap completed shader modules via LRU so prewarmed
// modules do not stay resident in RAM for the whole session (0 = unbounded legacy behavior).
size_t shader_module_cache_limit() noexcept {
  static const size_t limit = []() -> size_t {
    const char* env = std::getenv("AURORA_SHADER_MODULE_CACHE_LIMIT");
    if (env == nullptr || env[0] == '\0') {
      return 1024;
    }
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0') {
      return 1024;
    }
    return static_cast<size_t>(parsed);
  }();
  return limit;
}

struct CachedShaderModule {
  std::condition_variable ready;
  wgpu::ShaderModule module;
  std::list<ShaderConfig>::iterator lruIt;
  bool compiling = true;
  bool inLru = false;
};

std::mutex sShaderModuleCacheMutex;
absl::flat_hash_map<ShaderConfig, std::shared_ptr<CachedShaderModule>, ShaderConfigHash> sShaderModuleCache;
std::list<ShaderConfig> sShaderModuleLru;
uint64_t sShaderModuleCacheGeneration = 0;

wgpu::ShaderModule cached_shader_module(const ShaderConfig& config) {
  std::shared_ptr<CachedShaderModule> entry;
  uint64_t generation = 0;
  {
    std::unique_lock lock{sShaderModuleCacheMutex};
    const auto it = sShaderModuleCache.find(config);
    if (it == sShaderModuleCache.end()) {
      entry = std::make_shared<CachedShaderModule>();
      sShaderModuleCache.emplace(config, entry);
      generation = sShaderModuleCacheGeneration;
    } else {
      entry = it->second;
      if (!entry->compiling && entry->inLru) {
        sShaderModuleLru.splice(sShaderModuleLru.begin(), sShaderModuleLru, entry->lruIt);
      }
      entry->ready.wait(lock, [&] { return !entry->compiling; });
      return entry->module;
    }
  }

  auto module = build_shader(config);
  {
    std::lock_guard lock{sShaderModuleCacheMutex};
    entry->module = module;
    entry->compiling = false;
    const size_t limit = shader_module_cache_limit();
    if (generation == sShaderModuleCacheGeneration && limit > 0) {
      if (const auto it = sShaderModuleCache.find(config); it != sShaderModuleCache.end() && it->second == entry) {
        sShaderModuleLru.push_front(config);
        entry->lruIt = sShaderModuleLru.begin();
        entry->inLru = true;
        while (sShaderModuleLru.size() > limit) {
          const auto& victimKey = sShaderModuleLru.back();
          if (const auto victimIt = sShaderModuleCache.find(victimKey);
              victimIt != sShaderModuleCache.end() && !victimIt->second->compiling && victimIt->second->inLru) {
            victimIt->second->inLru = false;
            sShaderModuleCache.erase(victimIt);
          }
          sShaderModuleLru.pop_back();
        }
      }
    }
  }
  entry->ready.notify_all();
  return module;
}
} // namespace

wgpu::RenderPipeline create_pipeline(const PipelineConfig& config) {
  ZoneScoped;
  const auto shader = cached_shader_module(config.shaderConfig);
  if (!config.shaderConfig.vtxInput) {
    return build_pipeline(config, {}, shader, "GX Pipeline");
  }
  const auto layout = native_vertex_layout(config.shaderConfig);
  const u8 lineMode = config.shaderConfig.lineMode;
  // Lines and points: one instance per segment / point, its vertices as instance inputs. A line's
  // second end comes from a second binding of the same buffer one vertex further (render below).
  const bool twoEnds = lineMode == 1 || lineMode == 2;
  std::array<wgpu::VertexAttribute, NativeVertexLayout::MaxLocations * 2> attributes{};
  for (u32 i = 0; i < layout.locationCount; ++i) {
    wgpu::VertexFormat format = wgpu::VertexFormat::Uint8x4;
    switch (layout.locations[i].format) {
    case NativeVertexLayout::Uint8x4:
      format = wgpu::VertexFormat::Uint8x4;
      break;
    case NativeVertexLayout::Unorm8x4:
      format = wgpu::VertexFormat::Unorm8x4;
      break;
    case NativeVertexLayout::Float32x2:
      format = wgpu::VertexFormat::Float32x2;
      break;
    case NativeVertexLayout::Float32x3:
      format = wgpu::VertexFormat::Float32x3;
      break;
    }
    attributes[i] = wgpu::VertexAttribute{
        .format = format,
        .offset = layout.locations[i].offset,
        .shaderLocation = i,
    };
    if (twoEnds) {
      attributes[layout.locationCount + i] = attributes[i];
      attributes[layout.locationCount + i].shaderLocation = layout.locationCount + i;
    }
  }
  const auto stepMode = lineMode == 0 ? wgpu::VertexStepMode::Vertex : wgpu::VertexStepMode::Instance;
  const u64 arrayStride = static_cast<u64>(layout.stride) * (lineMode == 1 ? 2u : 1u);
  const std::array buffers{
      wgpu::VertexBufferLayout{
          .stepMode = stepMode,
          .arrayStride = arrayStride,
          .attributeCount = layout.locationCount,
          .attributes = attributes.data(),
      },
      wgpu::VertexBufferLayout{
          .stepMode = stepMode,
          .arrayStride = arrayStride,
          .attributeCount = layout.locationCount,
          .attributes = attributes.data() + layout.locationCount,
      },
  };
  return build_pipeline(config, ArrayRef<wgpu::VertexBufferLayout>{buffers.data(), twoEnds ? 2u : 1u}, shader,
                        "GX Pipeline");
}

void clear_shader_module_cache() {
  std::lock_guard lock{sShaderModuleCacheMutex};
  ++sShaderModuleCacheGeneration;
  sShaderModuleLru.clear();
  sShaderModuleCache.clear();
}

void render(const DrawData& data, const wgpu::RenderPassEncoder& pass, DrawEncodeState& state,
            bool requireReadyPipeline, const gfx::Range* uniformRangeOverride,
            const gfx::Range* vertRangeOverride) {
  if (!gfx::bind_pipeline(data.pipeline, pass, state.currentPipeline, requireReadyPipeline)) {
    if (frame_interpolation_diag_enabled()) UNLIKELY {
      diag_note_dropped_pipeline();
    }
    return;
  }

  // An interpolated presentation slot re-encodes the identical draw with only this range replaced; overriding here avoids copying the whole DrawData per draw per slot.
  const gfx::Range& uniformRange = uniformRangeOverride != nullptr ? *uniformRangeOverride : data.uniformRange;
  const gfx::Range& vertRange = vertRangeOverride != nullptr ? *vertRangeOverride : data.vertRange;
  // Draws that reuse the previous draw's uniform block (gx/shader_info.cpp build_uniform) keep the binding.
  if (uniformRange.offset != state.uniformOffset) {
    const std::array offsets{uniformRange.offset};
    pass.SetBindGroup(1, gfx::g_uniformBindGroup, offsets.size(), offsets.data());
    state.uniformOffset = uniformRange.offset;
  }
  // Resolved when the draw was recorded; see GXBindGroups.
  if (data.bindGroups.resolvedTextureBindGroup != nullptr &&
      data.bindGroups.resolvedTextureBindGroup != state.boundTextureBindGroup) {
    wgpuRenderPassEncoderSetBindGroup(pass.Get(), 2, data.bindGroups.resolvedTextureBindGroup, 0, nullptr);
    state.boundTextureBindGroup = data.bindGroups.resolvedTextureBindGroup;
  }
  if (data.dstAlpha != UINT32_MAX && data.dstAlpha != state.boundDstAlpha) {
    const wgpu::Color color{0.f, 0.f, 0.f, data.dstAlpha / 255.f};
    pass.SetBlendConstant(&color);
    state.boundDstAlpha = data.dstAlpha;
  }
  if (webgpu::g_indexPulling) {
    // The vertex shader reads index firstIndex + i itself (gx/shader.cpp, ibuf); base vertex is 0.
    pass.Draw(data.indexCount, data.instanceCount, static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t)));
    return;
  }
  if (data.vtxStride != 0 && data.expandedPrimitive) {
    // Decoded lines and points: their vertices are instance inputs, so the buffer is bound at the
    // draw's first vertex (instances ignore baseVertex), and once more one vertex further for a line's
    // second end (unused by points). vertex_demand leaves one spare vertex for that binding.
    if (!state.indexBufferBound) {
      pass.SetIndexBuffer(gfx::g_indexBuffer, wgpu::IndexFormat::Uint16, 0, wgpu::kWholeSize);
      state.indexBufferBound = true;
    }
    pass.SetVertexBuffer(0, gfx::g_vertexBuffer, vertRange.offset, wgpu::kWholeSize);
    pass.SetVertexBuffer(1, gfx::g_vertexBuffer, vertRange.offset + data.vtxStride, wgpu::kWholeSize);
    state.vertexBufferBound = false;
    pass.DrawIndexed(data.indexCount, data.instanceCount,
                     static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t)));
    return;
  }
  if (data.vtxStride != 0) {
    // Decoded vertices (gx/vertex_loader.hpp): the shared vertex buffer is bound once per pass and
    // each draw starts at its own vertex through baseVertex.
    if (!state.vertexBufferBound) {
      pass.SetVertexBuffer(0, gfx::g_vertexBuffer, 0, wgpu::kWholeSize);
      state.vertexBufferBound = true;
    }
    if (!state.indexBufferBound) {
      pass.SetIndexBuffer(gfx::g_indexBuffer, wgpu::IndexFormat::Uint16, 0, wgpu::kWholeSize);
      state.indexBufferBound = true;
    }
    pass.DrawIndexed(data.indexCount, data.instanceCount,
                     static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t)),
                     static_cast<int32_t>(vertRange.offset / data.vtxStride));
    return;
  }
  if (!state.indexBufferBound) {
    // Bound once for the pass; draws select their range with firstIndex below.
    pass.SetIndexBuffer(gfx::g_indexBuffer, wgpu::IndexFormat::Uint16, 0, wgpu::kWholeSize);
    state.indexBufferBound = true;
  }
  pass.DrawIndexed(data.indexCount, data.instanceCount,
                   static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t)));
}
} // namespace aurora::gx
