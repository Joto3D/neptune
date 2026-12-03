/*
 * SPDX-License-Identifier: MIT
 *
 * NGX transport subgroup (npt_transport_defs.h): DLSS super sampling run on
 * D3DMetal's own NGX, which uses MetalFX.
 */

#ifndef NPT_NGX_H
#define NPT_NGX_H

#include <stdbool.h>
#include <stdint.h>

struct npt_context;
struct npt_cs_decoder;
struct npt_cs_encoder;
struct npt_command_header;

bool
npt_dispatch_subgroup_ngx(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          struct npt_cs_encoder *enc,
                          const struct npt_command_header *header,
                          uint32_t method);

#endif /* NPT_NGX_H */
