#!/usr/bin/env python3
"""Backport upstream Mesa v11 (Mali-G715 / G615) onto Meari-Prototype/rk3588gpu-mesa (26.0.8)."""
from pathlib import Path
import shutil
import sys


def replace_once(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if new in text:
        print(f"SKIP (already applied): {path}")
        return
    if old not in text:
        raise RuntimeError(f"Pattern not found in {path}:\n{old!r}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    print(f"PATCHED: {path}")


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <mesa-src-dir>")
    mesa = Path(sys.argv[1]).resolve()
    here = Path(__file__).resolve().parent

    shutil.copyfile(here / "v11.xml", mesa / "src/panfrost/genxml/v11.xml")
    print(f"COPIED: {mesa / 'src/panfrost/genxml/v11.xml'}")

    # 9ff413aa: panfrost: build v11 support
    replace_once(
        mesa / "src/panfrost/genxml/decode.h",
        """void pandecode_cs_trace_v10(struct pandecode_context *ctx, uint64_t trace,
                            uint32_t trace_size, unsigned gpu_id);

void pandecode_interpret_cs_v12(""",
        """void pandecode_cs_trace_v10(struct pandecode_context *ctx, uint64_t trace,
                            uint32_t trace_size, unsigned gpu_id);

void pandecode_interpret_cs_v11(struct pandecode_context *ctx, uint64_t queue,
                                uint32_t size, unsigned gpu_id, uint32_t *regs);
void pandecode_cs_binary_v11(struct pandecode_context *ctx, uint64_t bin,
                             uint32_t bin_size, unsigned gpu_id);
void pandecode_cs_trace_v11(struct pandecode_context *ctx, uint64_t trace,
                            uint32_t trace_size, unsigned gpu_id);

void pandecode_interpret_cs_v12(""",
    )

    replace_once(
        mesa / "src/panfrost/genxml/decode_common.c",
        """   case 10:
      pandecode_interpret_cs_v10(ctx, queue_gpu_va, size, gpu_id, regs);
      break;
   case 12:""",
        """   case 10:
      pandecode_interpret_cs_v10(ctx, queue_gpu_va, size, gpu_id, regs);
      break;
   case 11:
      pandecode_interpret_cs_v11(ctx, queue_gpu_va, size, gpu_id, regs);
      break;
   case 12:""",
    )

    replace_once(
        mesa / "src/panfrost/genxml/gen_macros.h",
        """#elif (PAN_ARCH == 10)
#define GENX(X) X##_v10
#include "genxml/v10_pack.h"
#elif (PAN_ARCH == 12)""",
        """#elif (PAN_ARCH == 10)
#define GENX(X) X##_v10
#include "genxml/v10_pack.h"
#elif (PAN_ARCH == 11)
#define GENX(X) X##_v11
#include "genxml/v11_pack.h"
#elif (PAN_ARCH == 12)""",
    )

    replace_once(
        mesa / "src/panfrost/genxml/meson.build",
        "foreach packer : ['common', 'v4', 'v5', 'v6', 'v7', 'v9', 'v10', 'v12', 'v13']",
        "foreach packer : ['common', 'v4', 'v5', 'v6', 'v7', 'v9', 'v10', 'v11', 'v12', 'v13']",
    )
    replace_once(
        mesa / "src/panfrost/genxml/meson.build",
        "foreach ver : ['4', '5', '6', '7', '9', '10', '12', '13']",
        "foreach ver : ['4', '5', '6', '7', '9', '10', '11', '12', '13']",
    )

    replace_once(
        mesa / "src/panfrost/lib/meson.build",
        "pixel_format_versions = ['5', '6', '7', '9', '10', '12', '13']",
        "pixel_format_versions = ['5', '6', '7', '9', '10', '11', '12', '13']",
    )
    replace_once(
        mesa / "src/panfrost/lib/meson.build",
        "foreach ver : ['4', '5', '6', '7', '9', '10', '12', '13']",
        "foreach ver : ['4', '5', '6', '7', '9', '10', '11', '12', '13']",
    )

    replace_once(
        mesa / "src/panfrost/lib/pan_format.h",
        """extern const struct pan_blendable_format
   pan_blendable_formats_v10[PIPE_FORMAT_COUNT];
extern const struct pan_blendable_format
   pan_blendable_formats_v12[PIPE_FORMAT_COUNT];""",
        """extern const struct pan_blendable_format
   pan_blendable_formats_v10[PIPE_FORMAT_COUNT];
extern const struct pan_blendable_format
   pan_blendable_formats_v11[PIPE_FORMAT_COUNT];
extern const struct pan_blendable_format
   pan_blendable_formats_v12[PIPE_FORMAT_COUNT];""",
    )
    replace_once(
        mesa / "src/panfrost/lib/pan_format.h",
        """   FMT_TABLE(10);
   FMT_TABLE(12);
   FMT_TABLE(13);
#undef FMT_TABLE
   default:
      assert(!"Unsupported architecture");
      return NULL;
   }
}

#define pan_pipe_format_v4 pan_pipe_format_v5""",
        """   FMT_TABLE(10);
   FMT_TABLE(11);
   FMT_TABLE(12);
   FMT_TABLE(13);
#undef FMT_TABLE
   default:
      assert(!"Unsupported architecture");
      return NULL;
   }
}

#define pan_pipe_format_v4 pan_pipe_format_v5""",
    )
    replace_once(
        mesa / "src/panfrost/lib/pan_format.h",
        """extern const struct pan_format pan_pipe_format_v10[PIPE_FORMAT_COUNT];
extern const struct pan_format pan_pipe_format_v12[PIPE_FORMAT_COUNT];""",
        """extern const struct pan_format pan_pipe_format_v10[PIPE_FORMAT_COUNT];
extern const struct pan_format pan_pipe_format_v11[PIPE_FORMAT_COUNT];
extern const struct pan_format pan_pipe_format_v12[PIPE_FORMAT_COUNT];""",
    )
    replace_once(
        mesa / "src/panfrost/lib/pan_format.h",
        """pan_format_table(unsigned arch)
{
   switch (arch) {
#define FMT_TABLE(x) case x: return pan_pipe_format_v ## x
   FMT_TABLE(4);
   FMT_TABLE(5);
   FMT_TABLE(6);
   FMT_TABLE(7);
   FMT_TABLE(9);
   FMT_TABLE(10);
   FMT_TABLE(12);""",
        """pan_format_table(unsigned arch)
{
   switch (arch) {
#define FMT_TABLE(x) case x: return pan_pipe_format_v ## x
   FMT_TABLE(4);
   FMT_TABLE(5);
   FMT_TABLE(6);
   FMT_TABLE(7);
   FMT_TABLE(9);
   FMT_TABLE(10);
   FMT_TABLE(11);
   FMT_TABLE(12);""",
    )

    replace_once(
        mesa / "src/panfrost/libpan/libpan.h",
        """#elif (PAN_ARCH == 10)
#include "libpan_v10.h"
#elif (PAN_ARCH == 12)""",
        """#elif (PAN_ARCH == 10)
#include "libpan_v10.h"
#elif (PAN_ARCH == 11)
#include "libpan_v11.h"
#elif (PAN_ARCH == 12)""",
    )
    replace_once(
        mesa / "src/panfrost/libpan/libpan_shaders.h",
        """#elif (PAN_ARCH == 10)
#include "libpan_shaders_v10.h"
#elif (PAN_ARCH == 12)""",
        """#elif (PAN_ARCH == 10)
#include "libpan_shaders_v10.h"
#elif (PAN_ARCH == 11)
#include "libpan_shaders_v11.h"
#elif (PAN_ARCH == 12)""",
    )
    replace_once(
        mesa / "src/panfrost/libpan/meson.build",
        "  foreach ver : ['4', '5', '6', '7', '9', '10', '12', '13']",
        "  foreach ver : ['4', '5', '6', '7', '9', '10', '11', '12', '13']",
    )
    replace_once(
        mesa / "src/panfrost/libpan/meson.build",
        "foreach ver : pan_precomp_dir != '' ? [] : ['4', '5', '6', '7', '9', '10', '12', '13']",
        "foreach ver : pan_precomp_dir != '' ? [] : ['4', '5', '6', '7', '9', '10', '11', '12', '13']",
    )

    # c66177bd: panvk: add v11 support
    replace_once(
        mesa / "src/panfrost/vulkan/meson.build",
        "    'panvk_v6', 'panvk_v7', 'panvk_v9', 'panvk_v10', 'panvk_v12', 'panvk_v13',",
        "    'panvk_v6', 'panvk_v7', 'panvk_v9', 'panvk_v10', 'panvk_v11', 'panvk_v12', 'panvk_v13',",
    )
    replace_once(
        mesa / "src/panfrost/vulkan/meson.build",
        "valhall_archs = [9, 10]",
        "valhall_archs = [9, 10, 11]",
    )
    replace_once(
        mesa / "src/panfrost/vulkan/meson.build",
        "csf_archs = [10, 12, 13]",
        "csf_archs = [10, 11, 12, 13]",
    )
    replace_once(
        mesa / "src/panfrost/vulkan/meson.build",
        "panvk_build_archs = panvk_v10_only ? [10] : [6, 7, 10, 12, 13]",
        "panvk_build_archs = panvk_v10_only ? [10] : [6, 7, 10, 11, 12, 13]",
    )

    replace_once(
        mesa / "src/panfrost/vulkan/panvk_macros.h",
        """      case 10:                                                                 \\
         panvk_arch_name(name, v10)(__VA_ARGS__);                              \\
         break;                                                                \\
      case 12:""",
        """      case 10:                                                                 \\
         panvk_arch_name(name, v10)(__VA_ARGS__);                              \\
         break;                                                                \\
      case 11:                                                                 \\
         panvk_arch_name(name, v11)(__VA_ARGS__);                              \\
         break;                                                                \\
      case 12:""",
    )
    replace_once(
        mesa / "src/panfrost/vulkan/panvk_macros.h",
        """      case 10:                                                                 \\
         ret = panvk_arch_name(name, v10)(__VA_ARGS__);                        \\
         break;                                                                \\
      case 12:""",
        """      case 10:                                                                 \\
         ret = panvk_arch_name(name, v10)(__VA_ARGS__);                        \\
         break;                                                                \\
      case 11:                                                                 \\
         ret = panvk_arch_name(name, v11)(__VA_ARGS__);                        \\
         break;                                                                \\
      case 12:""",
    )
    replace_once(
        mesa / "src/panfrost/vulkan/panvk_macros.h",
        """#elif PAN_ARCH == 10
#define panvk_per_arch(name) panvk_arch_name(name, v10)
#elif PAN_ARCH == 12""",
        """#elif PAN_ARCH == 10
#define panvk_per_arch(name) panvk_arch_name(name, v10)
#elif PAN_ARCH == 11
#define panvk_per_arch(name) panvk_arch_name(name, v11)
#elif PAN_ARCH == 12""",
    )

    replace_once(
        mesa / "src/panfrost/vulkan/panvk_physical_device.c",
        """PER_ARCH_FUNCS(10);
PER_ARCH_FUNCS(12);""",
        """PER_ARCH_FUNCS(10);
PER_ARCH_FUNCS(11);
PER_ARCH_FUNCS(12);""",
    )

    replace_once(
        mesa / "src/panfrost/vulkan/panvk_physical_device.c",
        """   case 10:
   case 12:
   case 13:
      break;""",
        """   case 10:
   case 11:
   case 12:
   case 13:
      break;""",
    )

    replace_once(
        mesa / "src/panfrost/vulkan/panvk_video_queue.c",
        """PANVK_VIDEO_QUERY_PER_ARCH(10);
PANVK_VIDEO_QUERY_PER_ARCH(12);""",
        """PANVK_VIDEO_QUERY_PER_ARCH(10);
PANVK_VIDEO_QUERY_PER_ARCH(11);
PANVK_VIDEO_QUERY_PER_ARCH(12);""",
    )

    replace_once(
        mesa / "src/panfrost/vulkan/panvk_video_gpu.c",
        """PANVK_VIDEO_GPU_PER_ARCH(10);
PANVK_VIDEO_GPU_PER_ARCH(12);""",
        """PANVK_VIDEO_GPU_PER_ARCH(10);
PANVK_VIDEO_GPU_PER_ARCH(11);
PANVK_VIDEO_GPU_PER_ARCH(12);""",
    )

    # 73210bf6: panfrost: enable v11 gpu models (adapted for rk3588gpu-mesa 26.0.8 model format)
    replace_once(
        mesa / "src/panfrost/model/pan_model.c",
        """   FIFTHGEN_MODEL(0xc800, 4, "G720",  "TTIx",""",
        """   VALHALL_MODEL(0xb802, 4, "G715",   "TITx", MODEL_ANISO(ALL),  MODEL_TB_SIZES(32768, 16384),
                                              MODEL_RATES(4, 8, 128)),
   VALHALL_MODEL(0xb803, 4, "G615",   "TITx", MODEL_ANISO(ALL),  MODEL_TB_SIZES(32768, 16384),
                                              MODEL_RATES(4, 8, 128)),

   FIFTHGEN_MODEL(0xc800, 4, "G720",  "TTIx",""",
    )

    # Gallium panfrost: add v11 (Mali-G715 / G615)
    replace_once(
        mesa / "src/gallium/drivers/panfrost/meson.build",
        """elif host_machine.system() == 'windows'
  panfrost_versions = ['10', '12', '13']
else
  panfrost_versions = ['4', '5', '6', '7', '9', '10', '12', '13']""",
        """elif host_machine.system() == 'windows'
  panfrost_versions = ['10', '11', '12', '13']
else
  panfrost_versions = ['4', '5', '6', '7', '9', '10', '11', '12', '13']""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/meson.build",
        "  elif ver in ['10', '12', '13']",
        "  elif ver in ['10', '11', '12', '13']",
    )

    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_screen.h",
        """void panfrost_cmdstream_screen_init_v10(struct panfrost_screen *screen);
void panfrost_cmdstream_screen_init_v12(struct panfrost_screen *screen);""",
        """void panfrost_cmdstream_screen_init_v10(struct panfrost_screen *screen);
void panfrost_cmdstream_screen_init_v11(struct panfrost_screen *screen);
void panfrost_cmdstream_screen_init_v12(struct panfrost_screen *screen);""",
    )

    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_screen.c",
        """   case 10:
      panfrost_cmdstream_screen_init_v10(screen);
      break;
#ifndef PAN_V10_ONLY
   case 12:""",
        """   case 10:
      panfrost_cmdstream_screen_init_v10(screen);
      break;
   case 11:
      panfrost_cmdstream_screen_init_v11(screen);
      break;
#ifndef PAN_V10_ONLY
   case 12:""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_screen.c",
        "   caps->max_viewports = (dev->arch == 10 && screen->gs_enabled) ? PAN_MAX_VIEWPORTS : 1;",
        "   caps->max_viewports = ((dev->arch == 10 || dev->arch == 11) && screen->gs_enabled) ? PAN_MAX_VIEWPORTS : 1;",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_screen.c",
        """   caps->vs_layer_viewport = caps->tes_layer_viewport =
      (dev->arch == 10 && screen->gs_enabled);""",
        """   caps->vs_layer_viewport = caps->tes_layer_viewport =
      ((dev->arch == 10 || dev->arch == 11) && screen->gs_enabled);""",
    )

    # D3D12 UMD (src/panfrost/d3d12/): add v11 (Mali-G715 / G615)
    replace_once(
        mesa / "src/panfrost/d3d12/d3d12_arch.h",
        """#define D3D12_ARCH_V10 10
#define D3D12_ARCH_V12 12""",
        """#define D3D12_ARCH_V10 10
#define D3D12_ARCH_V11 11
#define D3D12_ARCH_V12 12""",
    )
    replace_once(
        mesa / "src/panfrost/d3d12/d3d12_arch.h",
        """#if PAN_ARCH == 10
#define d3d12_per_arch(name) d3d12_arch_name(name, v10)
#define D3D12_ARCH_VERSION "v10"
#elif PAN_ARCH == 12""",
        """#if PAN_ARCH == 10
#define d3d12_per_arch(name) d3d12_arch_name(name, v10)
#define D3D12_ARCH_VERSION "v10"
#elif PAN_ARCH == 11
#define d3d12_per_arch(name) d3d12_arch_name(name, v11)
#define D3D12_ARCH_VERSION "v11"
#elif PAN_ARCH == 12""",
    )
    replace_once(
        mesa / "src/panfrost/d3d12/d3d12_arch.h",
        """extern const struct d3d12_arch_funcs d3d12_v10_arch_funcs;
#ifndef PAN_D3D12_V10_ONLY
extern const struct d3d12_arch_funcs d3d12_v12_arch_funcs;""",
        """extern const struct d3d12_arch_funcs d3d12_v10_arch_funcs;
#ifndef PAN_D3D12_V10_ONLY
extern const struct d3d12_arch_funcs d3d12_v11_arch_funcs;
extern const struct d3d12_arch_funcs d3d12_v12_arch_funcs;""",
    )
    replace_once(
        mesa / "src/panfrost/d3d12/d3d12_arch.h",
        """   case D3D12_ARCH_V10:
      return &d3d12_v10_arch_funcs;
#ifndef PAN_D3D12_V10_ONLY
   case D3D12_ARCH_V12:""",
        """   case D3D12_ARCH_V10:
      return &d3d12_v10_arch_funcs;
#ifndef PAN_D3D12_V10_ONLY
   case D3D12_ARCH_V11:
      return &d3d12_v11_arch_funcs;
   case D3D12_ARCH_V12:""",
    )

    replace_once(
        mesa / "src/panfrost/d3d12/meson.build",
        "d3d12_build_archs = d3d12_strip_arch_libs ? [10] : [10, 12, 13]",
        "d3d12_build_archs = d3d12_strip_arch_libs ? [10] : [10, 11, 12, 13]",
    )

    # Enable Mesa on-disk shader cache for D3D10/11 as well as D3D9/OpenCL.
    replace_once(
        mesa / "src/gallium/targets/d3d10umd/d3d10_panfrost.c",
        """   if (open_disk_cache)
      panfrost_screen_open_disk_cache(screen);""",
        """   (void)open_disk_cache;
   panfrost_screen_open_disk_cache(screen);""",
    )

    # Persist compiled Panfrost blend shaders in screen->disk_cache to avoid
    # synchronous draw-thread recompiles on stacked/translucent UI elements.
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_blend_cso.h",
        """struct panfrost_bo;
struct panfrost_batch;""",
        """struct disk_cache;
struct panfrost_bo;
struct panfrost_batch;""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_blend_cso.h",
        """struct pan_blend_shader_cache {
   unsigned gpu_id;
   uint32_t gpu_variant;
   struct pan_pool *bin_pool;
   struct hash_table *shaders;
   simple_mtx_t lock;
};""",
        """struct pan_blend_shader_cache {
   unsigned gpu_id;
   uint32_t gpu_variant;
   struct pan_pool *bin_pool;
   struct disk_cache *disk_cache;
   struct hash_table *shaders;
   simple_mtx_t lock;
};""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_disk_cache.c",
        """void
panfrost_disk_cache_init(struct panfrost_screen *screen)
{
   screen->disk_cache = panfrost_disk_cache_create(screen);
}""",
        """void
panfrost_disk_cache_init(struct panfrost_screen *screen)
{
   screen->disk_cache = panfrost_disk_cache_create(screen);
   screen->dev.blend_shaders.disk_cache = screen->disk_cache;
}""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_disk_cache.c",
        """   if (screen->disk_cache != NULL)
      return;

   screen->disk_cache = panfrost_disk_cache_create(screen);""",
        """   if (screen->disk_cache != NULL) {
      screen->dev.blend_shaders.disk_cache = screen->disk_cache;
      return;
   }

   screen->disk_cache = panfrost_disk_cache_create(screen);
   screen->dev.blend_shaders.disk_cache = screen->disk_cache;""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_blend_cso.c",
        '#include "pan_context.h"\n',
        '#include "pan_context.h"\n#include "util/disk_cache.h"\n',
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_blend_cso.c",
        """   shader = rzalloc(cache->shaders, struct pan_blend_shader);
   shader->key = key;
   _mesa_hash_table_insert(cache->shaders, &shader->key, shader);

   nir_shader *nir =""",
        """   shader = rzalloc(cache->shaders, struct pan_blend_shader);
   shader->key = key;
   _mesa_hash_table_insert(cache->shaders, &shader->key, shader);

#if defined(ENABLE_SHADER_CACHE) && PAN_ARCH >= 6
   cache_key blend_cache_key;
   bool have_blend_cache_key = false;
   if (cache->disk_cache) {
      struct {
         uint32_t tag;
         uint32_t arch;
         uint32_t gpu_id;
         uint32_t gpu_variant;
         struct pan_blend_shader_key k;
      } key_blob;
      memset(&key_blob, 0, sizeof(key_blob));
      key_blob.tag = 0x50424c44u; /* 'PBLD' */
      key_blob.arch = PAN_ARCH;
      key_blob.gpu_id = cache->gpu_id;
      key_blob.gpu_variant = cache->gpu_variant;
      key_blob.k = key;
      disk_cache_compute_key(cache->disk_cache, &key_blob, sizeof(key_blob),
                             blend_cache_key);
      have_blend_cache_key = true;

      size_t cached_size = 0;
      uint8_t *cached = disk_cache_get(cache->disk_cache, blend_cache_key,
                                       &cached_size);
      if (cached) {
         if (cached_size >= 8) {
            uint32_t hdr[2];
            memcpy(hdr, cached, sizeof(hdr));
            if (hdr[1] > 0 && cached_size == 8 + (size_t)hdr[1]) {
               struct pan_ptr bin =
                  pan_pool_alloc_aligned(cache->bin_pool, hdr[1], 64);
               memcpy(bin.cpu, cached + 8, hdr[1]);
               shader->work_reg_count = hdr[0];
               shader->address = bin.gpu;
               free(cached);
               return shader;
            }
         }
         free(cached);
      }
   }
#endif

   nir_shader *nir =""",
    )
    replace_once(
        mesa / "src/gallium/drivers/panfrost/pan_blend_cso.c",
        """   struct pan_ptr bin =
      pan_pool_alloc_aligned(cache->bin_pool, binary.size, 64);
   memcpy(bin.cpu, binary.data, binary.size);
   util_dynarray_fini(&binary);""",
        """#if defined(ENABLE_SHADER_CACHE) && PAN_ARCH >= 6
   if (have_blend_cache_key && binary.size > 0 && binary.size <= (1u << 20)) {
      size_t blob_size = 8 + binary.size;
      uint8_t *blob = malloc(blob_size);
      if (blob) {
         uint32_t hdr[2] = { info.work_reg_count, (uint32_t)binary.size };
         memcpy(blob, hdr, sizeof(hdr));
         memcpy(blob + 8, binary.data, binary.size);
         disk_cache_put(cache->disk_cache, blend_cache_key, blob, blob_size,
                        NULL);
         free(blob);
      }
   }
#endif

   struct pan_ptr bin =
      pan_pool_alloc_aligned(cache->bin_pool, binary.size, 64);
   memcpy(bin.cpu, binary.data, binary.size);
   util_dynarray_fini(&binary);""",
    )


if __name__ == "__main__":
    main()
