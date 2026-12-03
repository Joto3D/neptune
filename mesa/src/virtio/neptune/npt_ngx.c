/*
 * SPDX-License-Identifier: MIT
 *
 * NptNgx: the guest end of the NGX transport subgroup. A guest NGX core
 * (nvngx.dll, outside Neptune) calls it to run DLSS super sampling in the
 * render server on D3DMetal's own NGX, which uses MetalFX. Neptune's rings
 * and TLS belong to this DLL, so the core cannot encode the commands itself.
 */

#include "npt_com.h"
#include "npt_cs.h"
#include "npt_ring.h"
#include "npt_transport_defs.h"

#include <string.h>

#define NPT_NGX_OK   0x1
#define NPT_NGX_FAIL ((int)0xBAD00000)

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
         if (params[i].type == NPT_NGX_PARAM_D3D12_RES)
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
