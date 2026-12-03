/*
 * SPDX-License-Identifier: MIT
 *
 * The host end of the NGX transport subgroup: a guest NGX core's DLSS calls,
 * replayed on D3DMetal's own NVSDK_NGX_D3D12_* exports, which run MetalFX.
 * Only the x86_64 server drives D3DMetal; any other backend answers "not
 * supported", so the game falls back to its own upscaler.
 *
 * D3DMetal's NGX exports and NVSDK_NGX_Parameter members are MS ABI (their
 * prologues keep rsi, rdi and xmm6-15), as its D3D exports. Its parameter
 * object is filled through those exported members, never through a vtable.
 */

#include "npt_ngx.h"

#include <pthread.h>
#include <string.h>

#ifdef HAVE_DLFCN_H
#include <dlfcn.h>
#endif

#include "npt_common.h"
#include "npt_context.h"
#include "npt_cs.h"
#include "npt_library.h"
#include "npt_renderer.h"
#include "npt_transport_defs.h"

#define NGX_OK           0x1
#define NGX_FAIL         ((int)0xBAD00000)
#define NGX_FAIL_NOTSUPP ((int)0xBAD00001)
#define NPT_NGX_MAX_FEATURES 32u

typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_init_ext)(unsigned long long app, const uint16_t *path, void *dev,
                                                      int sdk, const void *info);
typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_params)(void **out);
typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_destroy)(void *params);
typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_create)(void *list, int feature, void *params, void **handle);
typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_evaluate)(void *list, const void *handle, void *params, void *cb);
typedef int (NPT_STDMETHODCALLTYPE *pfn_ngx_release)(void *handle);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_ptr)(void *p, const char *k, void *v);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_i)(void *p, const char *k, int v);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_u)(void *p, const char *k, unsigned v);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_d)(void *p, const char *k, double v);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_f)(void *p, const char *k, float v);
typedef void (NPT_STDMETHODCALLTYPE *pfn_set_u64)(void *p, const char *k, unsigned long long v);

static struct {
   pthread_mutex_t lock;
   bool resolved;
   const char *why_not;
   pfn_ngx_init_ext init_ext;
   pfn_ngx_params alloc;
   pfn_ngx_destroy destroy;
   pfn_ngx_create create;
   pfn_ngx_evaluate evaluate;
   pfn_ngx_release release;
   pfn_set_ptr set_res12;
   pfn_set_i set_i;
   pfn_set_u set_u;
   pfn_set_d set_d;
   pfn_set_f set_f;
   pfn_set_u64 set_u64;
   void *features[NPT_NGX_MAX_FEATURES];
   unsigned evaluate_failures;
} ngx = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* NULL once D3DMetal's NGX is reachable, otherwise why not. Under ngx.lock. */
static const char *
npt_ngx_resolve(void)
{
   if (ngx.resolved)
      return ngx.why_not;
   ngx.resolved = true;
#if defined(HAVE_DLFCN_H) && defined(__APPLE__) && defined(__x86_64__)
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib || lib->backend != NPT_BACKEND_D3DMETAL || !lib->d3d12_module)
      return ngx.why_not = "the D3D12 backend is not D3DMetal";
   /* d3dmetal-native loads D3DMetal RTLD_LOCAL: reach it through the path it loaded (as npt_d3dmetal_quirks.c). */
   const char *(*framework_path)(void) =
      ((union { void *p; const char *(*f)(void); }){ .p = dlsym(lib->d3d12_module, "dmn_framework_path") }).f;
   const char *path = framework_path ? framework_path() : NULL;
   void *d3dm = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD) : NULL;
   if (!d3dm)
      return ngx.why_not = "D3DMetal.framework is not loaded";
#define NGX_SYM(field, name) \
   if (!(*(void **)&ngx.field = dlsym(d3dm, name))) return ngx.why_not = "D3DMetal has no " name;
   NGX_SYM(init_ext, "NVSDK_NGX_D3D12_Init_Ext")
   NGX_SYM(alloc, "NVSDK_NGX_D3D12_AllocateParameters")
   NGX_SYM(destroy, "NVSDK_NGX_D3D12_DestroyParameters")
   NGX_SYM(create, "NVSDK_NGX_D3D12_CreateFeature")
   NGX_SYM(evaluate, "NVSDK_NGX_D3D12_EvaluateFeature")
   NGX_SYM(release, "NVSDK_NGX_D3D12_ReleaseFeature")
   NGX_SYM(set_res12, "_ZN19NVSDK_NGX_Parameter3SetEPKcP14ID3D12Resource")
   NGX_SYM(set_i, "_ZN19NVSDK_NGX_Parameter3SetEPKci")
   NGX_SYM(set_u, "_ZN19NVSDK_NGX_Parameter3SetEPKcj")
   NGX_SYM(set_d, "_ZN19NVSDK_NGX_Parameter3SetEPKcd")
   NGX_SYM(set_f, "_ZN19NVSDK_NGX_Parameter3SetEPKcf")
   NGX_SYM(set_u64, "_ZN19NVSDK_NGX_Parameter3SetEPKcy")
#undef NGX_SYM
   npt_log("ngx: D3DMetal's NGX resolved (%s)", path);
   return NULL;
#else
   return ngx.why_not = "this render server does not drive D3DMetal";
#endif
}

static bool
npt_ngx_known(void *handle)
{
   for (unsigned i = 0; i < NPT_NGX_MAX_FEATURES; i++)
      if (handle && ngx.features[i] == handle)
         return true;
   return false;
}

/* A D3DMetal parameter object holding the guest's values. Resources are
 * looked up permissively: a stale id leaves the key unset instead of tearing
 * the ring down. Pointers and D3D11 resources cannot cross and are left out. */
static void *
npt_ngx_params(struct npt_context *ctx, const struct npt_ngx_param *params, uint32_t count)
{
   void *p = NULL;
   if (ngx.alloc(&p) != NGX_OK || !p)
      return NULL;
   for (uint32_t i = 0; i < count; i++) {
      char key[NPT_NGX_KEY_LEN];
      memcpy(key, params[i].key, sizeof(key));
      key[sizeof(key) - 1] = '\0';
      const uint64_t v = params[i].value;
      switch (params[i].type) {
      case NPT_NGX_PARAM_D3D12_RES: {
         /* No decoder: an async EVALUATE may name a resource the game has released since, which must not be fatal. */
         void *res = v ? npt_context_lookup_object(ctx, NULL, v, NPT_OBJECT_TYPE_IUNKNOWN) : NULL;
         ngx.set_res12(p, key, res);
         break;
      }
      case NPT_NGX_PARAM_INT:    ngx.set_i(p, key, (int)(uint32_t)v); break;
      case NPT_NGX_PARAM_UINT:   ngx.set_u(p, key, (unsigned)v); break;
      case NPT_NGX_PARAM_U64:    ngx.set_u64(p, key, v); break;
      case NPT_NGX_PARAM_DOUBLE: { double d; memcpy(&d, &v, sizeof(d)); ngx.set_d(p, key, d); break; }
      case NPT_NGX_PARAM_FLOAT: {
         uint32_t bits = (uint32_t)v; float f; memcpy(&f, &bits, sizeof(f)); ngx.set_f(p, key, f); break;
      }
      default: break;
      }
   }
   return p;
}

static void
npt_ngx_reply(struct npt_cs_encoder *enc, const struct npt_command_header *header, int result, uint64_t handle)
{
   if (!(header->cmd_flags & NPT_CMD_FLAG_REPLY))
      return;
   struct npt_cmd_ngx_reply reply;
   memset(&reply, 0, sizeof(reply));
   reply.header.cmd_type = header->cmd_type;
   reply.header.cmd_return = (uint32_t)result;
   reply.handle = handle;
   if (npt_cs_encoder_acquire(enc)) {
      npt_cs_encoder_write(enc, sizeof(reply), &reply, sizeof(reply));
      npt_cs_encoder_release(enc);
   }
}

static void
npt_ngx_init(struct npt_context *ctx, struct npt_cs_decoder *dec, struct npt_cs_encoder *enc,
             const struct npt_command_header *header)
{
   struct npt_cmd_ngx_init cmd;
   npt_cs_decoder_read(dec, sizeof(cmd) - sizeof(cmd.header), &cmd.app_id, sizeof(cmd) - sizeof(cmd.header));
   if (npt_cs_decoder_get_fatal(dec))
      return;
   void *device = npt_context_lookup_object(ctx, dec, header->object_id, NPT_OBJECT_TYPE_ID3D12DEVICE);
   int result = NGX_FAIL_NOTSUPP;
   pthread_mutex_lock(&ngx.lock);
   const char *why_not = npt_ngx_resolve();
   if (!why_not && device) {
      static const uint16_t data_path[] = { '.', '/', 0 };
      result = ngx.init_ext(cmd.app_id, data_path, device, cmd.sdk_version, NULL);
   }
   pthread_mutex_unlock(&ngx.lock);
   npt_log("ngx: Init_Ext app %llu sdk 0x%x -> 0x%08x%s%s", (unsigned long long)cmd.app_id, cmd.sdk_version,
           (unsigned)result, why_not ? ": " : "", why_not ? why_not : "");
   npt_ngx_reply(enc, header, result, 0);
}

static void
npt_ngx_feature(struct npt_context *ctx, struct npt_cs_decoder *dec, struct npt_cs_encoder *enc,
                const struct npt_command_header *header, uint32_t method)
{
   static struct npt_cmd_ngx_feature cmd; /* one ring thread per call; under ngx.lock below */
   pthread_mutex_lock(&ngx.lock);
   const size_t fixed = offsetof(struct npt_cmd_ngx_feature, params) - sizeof(cmd.header);
   npt_cs_decoder_read(dec, fixed, &cmd.handle, fixed);
   if (npt_cs_decoder_get_fatal(dec) || cmd.count > NPT_NGX_MAX_PARAMS) {
      if (cmd.count > NPT_NGX_MAX_PARAMS) {
         npt_log("ngx: %u parameters, more than %u", cmd.count, NPT_NGX_MAX_PARAMS);
         npt_cs_decoder_set_fatal(dec);
      }
      pthread_mutex_unlock(&ngx.lock);
      return;
   }
   const size_t bytes = (size_t)cmd.count * sizeof(struct npt_ngx_param);
   if (bytes)
      npt_cs_decoder_read(dec, bytes, cmd.params, bytes);
   if (npt_cs_decoder_get_fatal(dec)) {
      pthread_mutex_unlock(&ngx.lock);
      return;
   }

   int result = NGX_FAIL_NOTSUPP;
   uint64_t out = 0;
   const char *why_not = npt_ngx_resolve();
   void *handle = (void *)(uintptr_t)cmd.handle;
   if (!why_not) {
      switch (method) {
      case NPT_TRANSPORT_NGX_CREATE:
      case NPT_TRANSPORT_NGX_EVALUATE: {
         void *list = npt_context_lookup_object(ctx, dec, header->object_id,
                                                NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
         if (!list || (method == NPT_TRANSPORT_NGX_EVALUATE && !npt_ngx_known(handle))) {
            result = NGX_FAIL;
            break;
         }
         void *params = npt_ngx_params(ctx, cmd.params, cmd.count);
         if (!params) {
            result = NGX_FAIL;
            break;
         }
         if (method == NPT_TRANSPORT_NGX_CREATE) {
            void *created = NULL;
            result = ngx.create(list, cmd.feature, params, &created);
            for (unsigned i = 0; result == NGX_OK && created && i < NPT_NGX_MAX_FEATURES; i++)
               if (!ngx.features[i]) { ngx.features[i] = created; out = (uint64_t)(uintptr_t)created; break; }
            if (result == NGX_OK && created && !out) {
               ngx.release(created);
               result = NGX_FAIL;
            }
            npt_log("ngx: CreateFeature %d (%u params) -> 0x%08x handle %p", cmd.feature, cmd.count,
                    (unsigned)result, created);
         } else {
            result = ngx.evaluate(list, handle, params, NULL);
            if (result != NGX_OK && ngx.evaluate_failures++ < 8)
               npt_log("ngx: EvaluateFeature %p (%u params) -> 0x%08x", handle, cmd.count, (unsigned)result);
         }
         ngx.destroy(params);
         break;
      }
      case NPT_TRANSPORT_NGX_RELEASE:
         if (npt_ngx_known(handle)) {
            result = ngx.release(handle);
            for (unsigned i = 0; i < NPT_NGX_MAX_FEATURES; i++)
               if (ngx.features[i] == handle) ngx.features[i] = NULL;
         }
         break;
      }
   }
   pthread_mutex_unlock(&ngx.lock);
   npt_ngx_reply(enc, header, result, out);
}

bool
npt_dispatch_subgroup_ngx(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          struct npt_cs_encoder *enc,
                          const struct npt_command_header *header,
                          uint32_t method)
{
   switch (method) {
   case NPT_TRANSPORT_NGX_INIT:
      npt_ngx_init(ctx, dec, enc, header);
      return true;
   case NPT_TRANSPORT_NGX_CREATE:
   case NPT_TRANSPORT_NGX_EVALUATE:
   case NPT_TRANSPORT_NGX_RELEASE:
      npt_ngx_feature(ctx, dec, enc, header, method);
      return true;
   default:
      return false;
   }
}
