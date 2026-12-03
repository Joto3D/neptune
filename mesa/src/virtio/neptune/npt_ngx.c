/*
 * SPDX-License-Identifier: MIT
 *
 * NptNgx: the guest end of the NGX transport subgroup. A guest NGX core
 * (nvngx.dll, outside Neptune) calls it to run DLSS super sampling in the
 * render server on D3DMetal's own NGX, which uses MetalFX. Neptune's rings
 * and TLS belong to this DLL, so the core cannot encode the commands itself.
 *
 * NptFrameGen: frame generation for a game that has DLSS but no frame
 * generation of its own. Each DLSS evaluate leaves its depth, motion vectors
 * and their scale here; the swapchain's Present hands over the finished
 * frame, and D3DMetal's NGX frame generation (MetalFX frame interpolation)
 * makes the frame half way between it and the one before.
 */

#include "npt_com.h"
#include "npt_cs.h"
#include "npt_ring.h"
#include "npt_transport_defs.h"

#include "util/os_misc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define NPT_NGX_OK   0x1
#define NPT_NGX_FAIL ((int)0xBAD00000)
#define NPT_NGX_FEATURE_SUPER_SAMPLING   1
#define NPT_NGX_FEATURE_FRAME_GENERATION 11

/* Sends one command. Resource params carry the game's ID3D12Resource
 * pointer, or already an object id when `ids` is set. */
static int
ngx_submit(uint32_t op, void *target, uint64_t app_or_handle, int sdk_or_feature,
           const struct npt_ngx_param *params, uint32_t count,
           uint64_t *out_handle, bool ids)
{
   if (!target || count > NPT_NGX_MAX_PARAMS || (count && !params) ||
       op > NPT_TRANSPORT_NGX_RELEASE)
      return NPT_NGX_FAIL;
   struct npt_ring *ring = npt_com_self_ring(target);
   if (!ring)
      return NPT_NGX_FAIL;

   const bool reply = op == NPT_TRANSPORT_NGX_INIT ||
                      op == NPT_TRANSPORT_NGX_CREATE;
   struct npt_cmd_ngx_init init;
   struct npt_cmd_ngx_feature feature;
   void *cmd;
   size_t size;

   if (op == NPT_TRANSPORT_NGX_INIT) {
      memset(&init, 0, sizeof(init));
      init.app_id = app_or_handle;
      init.sdk_version = sdk_or_feature;
      cmd = &init;
      size = sizeof(init);
   } else {
      memset(&feature, 0, offsetof(struct npt_cmd_ngx_feature, params));
      feature.handle = app_or_handle;
      feature.feature = sdk_or_feature;
      feature.count = count;
      for (uint32_t i = 0; i < count; i++) {
         feature.params[i] = params[i];
         feature.params[i].key[NPT_NGX_KEY_LEN - 1] = '\0';
         if (params[i].type == NPT_NGX_PARAM_D3D12_RES && !ids)
            feature.params[i].value =
               npt_object_get_id((const void *)(uintptr_t)params[i].value);
      }
      cmd = &feature;
      size = offsetof(struct npt_cmd_ngx_feature, params) +
             (size_t)count * sizeof(struct npt_ngx_param);
   }

   struct npt_command_header *header = cmd;
   header->cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_NGX, op);
   header->cmd_flags = reply ? NPT_CMD_FLAG_REPLY : 0;
   header->cmd_size = (uint32_t)size;
   header->object_id = npt_object_get_id(target);

   struct npt_ring_submit_command submit;
   memset(&submit, 0, sizeof(submit));
   struct npt_cs_encoder *enc = npt_ring_submit_command_init(
      ring, &submit, cmd, size,
      reply ? sizeof(struct npt_cmd_ngx_reply) : 0);
   if (enc)
      enc->cur = (uint8_t *)cmd + size;
   npt_ring_submit_command(ring, &submit);
   if (!reply)
      return NPT_NGX_OK;

   int result = NPT_NGX_FAIL;
   struct npt_cs_decoder *dec = npt_ring_get_command_reply(ring, &submit);
   if (dec && dec->cur && dec->end &&
       (size_t)(dec->end - dec->cur) >= sizeof(struct npt_cmd_ngx_reply)) {
      const struct npt_cmd_ngx_reply *answer =
         (const struct npt_cmd_ngx_reply *)dec->cur;
      result = (int)answer->header.cmd_return;
      if (out_handle)
         *out_handle = answer->handle;
   }
   if (dec)
      npt_ring_free_command_reply(ring, &submit);
   return result;
}

/* ---- what the last DLSS evaluate used, for frame generation ---------- */

struct ngx_dlss_inputs {
   SRWLOCK lock;
   uint64_t seq;                /* ++ per DLSS evaluate with depth + MVs */
   uint64_t depth, mvecs;       /* object ids */
   float mv_scale_x, mv_scale_y, jitter_x, jitter_y;
   uint32_t render_w, render_h; /* DLSS input size (render resolution) */
   uint32_t create_w, create_h;
   int depth_inverted;
};
static struct ngx_dlss_inputs last = { SRWLOCK_INIT };

static const struct npt_ngx_param *
param_find(const struct npt_ngx_param *p, uint32_t n, const char *key)
{
   for (uint32_t i = 0; i < n; i++)
      if (!strncmp(p[i].key, key, NPT_NGX_KEY_LEN))
         return &p[i];
   return NULL;
}

static float
param_float(const struct npt_ngx_param *p, uint32_t n, const char *key, float fallback)
{
   const struct npt_ngx_param *e = param_find(p, n, key);
   if (!e)
      return fallback;
   if (e->type == NPT_NGX_PARAM_FLOAT) {
      uint32_t u = (uint32_t)e->value;
      float f;
      memcpy(&f, &u, sizeof f);
      return f;
   }
   if (e->type == NPT_NGX_PARAM_DOUBLE) {
      double d;
      memcpy(&d, &e->value, sizeof d);
      return (float)d;
   }
   return (float)(int64_t)e->value;
}

static uint32_t
param_uint(const struct npt_ngx_param *p, uint32_t n, const char *key, uint32_t fallback)
{
   const struct npt_ngx_param *e = param_find(p, n, key);
   return e ? (uint32_t)e->value : fallback;
}

static void
note_create(int feature, const struct npt_ngx_param *p, uint32_t n)
{
   if (feature != NPT_NGX_FEATURE_SUPER_SAMPLING)
      return;
   AcquireSRWLockExclusive(&last.lock);
   last.create_w = param_uint(p, n, "Width", 0);
   last.create_h = param_uint(p, n, "Height", 0);
   /* NVSDK_NGX_DLSS_Feature_Flags_DepthInverted */
   last.depth_inverted = (param_uint(p, n, "DLSS.Feature.Create.Flags", 0) & 0x8) != 0;
   ReleaseSRWLockExclusive(&last.lock);
}

static void
note_evaluate(const struct npt_ngx_param *p, uint32_t n)
{
   const struct npt_ngx_param *depth = param_find(p, n, "Depth");
   const struct npt_ngx_param *mvecs = param_find(p, n, "MotionVectors");
   if (!depth || !mvecs || depth->type != NPT_NGX_PARAM_D3D12_RES ||
       mvecs->type != NPT_NGX_PARAM_D3D12_RES || !depth->value || !mvecs->value)
      return;
   AcquireSRWLockExclusive(&last.lock);
   last.depth = npt_object_get_id((const void *)(uintptr_t)depth->value);
   last.mvecs = npt_object_get_id((const void *)(uintptr_t)mvecs->value);
   last.mv_scale_x = param_float(p, n, "MV.Scale.X", 1.0f);
   last.mv_scale_y = param_float(p, n, "MV.Scale.Y", 1.0f);
   last.jitter_x = param_float(p, n, "Jitter.Offset.X", 0.0f);
   last.jitter_y = param_float(p, n, "Jitter.Offset.Y", 0.0f);
   last.render_w = param_uint(p, n, "DLSS.Render.Subrect.Dimensions.Width", last.create_w);
   last.render_h = param_uint(p, n, "DLSS.Render.Subrect.Dimensions.Height", last.create_h);
   last.seq++;
   ReleaseSRWLockExclusive(&last.lock);
}

NPT_DLLEXPORT int
NptNgx(uint32_t op, void *target, uint64_t app_or_handle, int sdk_or_feature,
       const struct npt_ngx_param *params, uint32_t count,
       uint64_t *out_handle);

/* op: NPT_TRANSPORT_NGX_*. target: the ID3D12Device (INIT, RELEASE) or the
 * ID3D12GraphicsCommandList (CREATE, EVALUATE), Neptune wrappers both.
 * D3D12 resource params carry the game's ID3D12Resource pointer and are sent
 * as object ids. Returns the host's NGX result; EVALUATE and RELEASE are async
 * and answer NPT_NGX_OK once queued. */
NPT_DLLEXPORT int
NptNgx(uint32_t op, void *target, uint64_t app_or_handle, int sdk_or_feature,
       const struct npt_ngx_param *params, uint32_t count,
       uint64_t *out_handle)
{
   if (count <= NPT_NGX_MAX_PARAMS && (params || !count)) {
      if (op == NPT_TRANSPORT_NGX_CREATE)
         note_create(sdk_or_feature, params, count);
      else if (op == NPT_TRANSPORT_NGX_EVALUATE)
         note_evaluate(params, count);
   }
   return ngx_submit(op, target, app_or_handle, sdk_or_feature, params, count,
                     out_handle, false);
}

/* ---- frame generation ------------------------------------------------ */

enum {
   NPT_FRAMEGEN_CREATE   = 0, /* list: records nothing; makes the feature for width x height */
   NPT_FRAMEGEN_EVALUATE = 1, /* list: records the interpolation; 0 when no DLSS ran since the last one */
   NPT_FRAMEGEN_RELEASE  = 2,
   NPT_FRAMEGEN_INFO     = 3, /* backbuffer: uint32_t[2] that gets DLSS's render width and height */
};
#define NPT_FRAMEGEN_RESET 0x1u

static struct {
   SRWLOCK lock;
   uint64_t handle;  /* host feature handle */
   uint64_t used_seq;
   uint32_t w, h;
} fg = { SRWLOCK_INIT };

static void
put(struct npt_ngx_param *p, uint32_t *n, const char *key, uint32_t type, uint64_t value)
{
   memset(&p[*n], 0, sizeof p[*n]);
   strncpy(p[*n].key, key, NPT_NGX_KEY_LEN - 1);
   p[*n].type = type;
   p[*n].value = value;
   (*n)++;
}

static void
put_float(struct npt_ngx_param *p, uint32_t *n, const char *key, float f)
{
   uint32_t u;
   memcpy(&u, &f, sizeof u);
   put(p, n, key, NPT_NGX_PARAM_FLOAT, u);
}

static float
option_float(const char *name, float fallback)
{
   const char *s = os_get_option(name);
   if (!s || !*s)
      return fallback;
   float v = strtof(s, NULL);
   return v > 0.0f && isfinite(v) ? v : fallback;
}

NPT_DLLEXPORT int
NptFrameGen(uint32_t op, void *list, void *backbuffer, void *out_interpolated,
            void *out_real, uint32_t width, uint32_t height, uint32_t flags);

/* list: a Neptune ID3D12GraphicsCommandList, open for recording (CREATE,
 * EVALUATE) or any Neptune object of the device (RELEASE). The resources
 * are Neptune ID3D12Resource wrappers; the outputs need unordered access.
 * Returns NPT_NGX_OK, 0 when EVALUATE had nothing new to interpolate from,
 * or the NGX failure.  INFO needs no list. */
NPT_DLLEXPORT int
NptFrameGen(uint32_t op, void *list, void *backbuffer, void *out_interpolated,
            void *out_real, uint32_t width, uint32_t height, uint32_t flags)
{
   static struct npt_ngx_param p[48];
   uint32_t n = 0;
   int r = NPT_NGX_FAIL;

   if (op == NPT_FRAMEGEN_INFO) {
      if (!backbuffer)
         return NPT_NGX_FAIL;
      AcquireSRWLockShared(&last.lock);
      ((uint32_t *)backbuffer)[0] = last.seq ? last.render_w : 0;
      ((uint32_t *)backbuffer)[1] = last.seq ? last.render_h : 0;
      ReleaseSRWLockShared(&last.lock);
      return NPT_NGX_OK;
   }

   AcquireSRWLockExclusive(&fg.lock);
   switch (op) {
   case NPT_FRAMEGEN_CREATE:
      if (fg.handle) {
         ngx_submit(NPT_TRANSPORT_NGX_RELEASE, list, fg.handle, 0, NULL, 0, NULL, true);
         fg.handle = 0;
      }
      put(p, &n, "CreationNodeMask", NPT_NGX_PARAM_UINT, 1);
      put(p, &n, "VisibilityNodeMask", NPT_NGX_PARAM_UINT, 1);
      put(p, &n, "Width", NPT_NGX_PARAM_UINT, width);
      put(p, &n, "Height", NPT_NGX_PARAM_UINT, height);
      r = ngx_submit(NPT_TRANSPORT_NGX_CREATE, list, 0, NPT_NGX_FEATURE_FRAME_GENERATION,
                     p, n, &fg.handle, true);
      if (r != NPT_NGX_OK)
         fg.handle = 0;
      fg.w = width;
      fg.h = height;
      break;

   case NPT_FRAMEGEN_EVALUATE: {
      if (!fg.handle || !backbuffer || !out_interpolated || !out_real)
         break;
      AcquireSRWLockShared(&last.lock);
      const bool fresh = last.seq != fg.used_seq && last.depth && last.mvecs &&
                         last.render_w && last.render_h;
      const struct ngx_dlss_inputs in = last;
      ReleaseSRWLockShared(&last.lock);
      if (!fresh) {
         r = 0;
         break;
      }
      fg.used_seq = in.seq;
      put(p, &n, "DLSSG.Backbuffer", NPT_NGX_PARAM_D3D12_RES, npt_object_get_id(backbuffer));
      put(p, &n, "DLSSG.OutputInterpolated", NPT_NGX_PARAM_D3D12_RES,
          npt_object_get_id(out_interpolated));
      put(p, &n, "DLSSG.OutputReal", NPT_NGX_PARAM_D3D12_RES, npt_object_get_id(out_real));
      put(p, &n, "DLSSG.Depth", NPT_NGX_PARAM_D3D12_RES, in.depth);
      put(p, &n, "DLSSG.MVecs", NPT_NGX_PARAM_D3D12_RES, in.mvecs);
      put(p, &n, "DLSSG.DepthSubrectWidth", NPT_NGX_PARAM_UINT, in.render_w);
      put(p, &n, "DLSSG.DepthSubrectHeight", NPT_NGX_PARAM_UINT, in.render_h);
      put(p, &n, "DLSSG.MVecsSubrectWidth", NPT_NGX_PARAM_UINT, in.render_w);
      put(p, &n, "DLSSG.MVecsSubrectHeight", NPT_NGX_PARAM_UINT, in.render_h);
      /* DLSS scales motion vectors to render pixels; frame generation wants
       * them as a fraction of the screen, in the same direction. */
      put_float(p, &n, "DLSSG.MvecScaleX", in.mv_scale_x / (float)in.render_w);
      put_float(p, &n, "DLSSG.MvecScaleY", in.mv_scale_y / (float)in.render_h);
      put_float(p, &n, "DLSSG.JitterOffsetX", in.jitter_x);
      put_float(p, &n, "DLSSG.JitterOffsetY", in.jitter_y);
      put(p, &n, "DLSSG.DepthInverted", NPT_NGX_PARAM_INT, (uint32_t)in.depth_inverted);
      /* DLSS is not told the camera; MetalFX uses these to linearise depth.
       * NPT_FRAMEGEN_FOV (vertical, degrees), _NEAR and _FAR override. */
      const float fov = option_float("NPT_FRAMEGEN_FOV", 70.0f) * 3.14159265f / 180.0f;
      put_float(p, &n, "DLSSG.CameraFOV", fov);
      put_float(p, &n, "DLSSG.CameraAspectRatio", (float)width / (float)(height ? height : 1));
      put_float(p, &n, "DLSSG.CameraNear", option_float("NPT_FRAMEGEN_NEAR", 0.1f));
      put_float(p, &n, "DLSSG.CameraFar", option_float("NPT_FRAMEGEN_FAR", 1000.0f));
      put(p, &n, "DLSSG.Reset", NPT_NGX_PARAM_INT, (flags & NPT_FRAMEGEN_RESET) ? 1 : 0);
      r = ngx_submit(NPT_TRANSPORT_NGX_EVALUATE, list, fg.handle, 0, p, n, NULL, true);
      break;
   }

   case NPT_FRAMEGEN_RELEASE:
      if (fg.handle)
         ngx_submit(NPT_TRANSPORT_NGX_RELEASE, list, fg.handle, 0, NULL, 0, NULL, true);
      fg.handle = 0;
      r = NPT_NGX_OK;
      break;
   }
   ReleaseSRWLockExclusive(&fg.lock);
   return r;
}
