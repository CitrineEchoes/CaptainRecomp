#pragma once
#import <Metal/Metal.h>
#include "nvn.h"

static inline void metal_set_3d_render_plane(MTLRenderPassColorAttachmentDescriptor *attachment,
                                              const NvnTextureView *view) {
    id<MTLTexture> tex = attachment.texture;
    if (tex.textureType != MTLTextureType3D) return;
    NSUInteger plane = view && (view->setmask & 2) ? view->min_layer : 0;
    attachment.depthPlane = MIN(plane, tex.depth - 1);
}
