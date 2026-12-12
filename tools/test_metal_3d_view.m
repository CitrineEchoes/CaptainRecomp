#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include "../runtime/nvn/metal_view.h"

static int check(BOOL condition, const char *message) {
    if (!condition) fprintf(stderr, "FAIL: %s\n", message);
    return condition ? 0 : 1;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return 1; }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType3D;
        desc.pixelFormat = MTLPixelFormatRG11B10Float;
        desc.width = desc.height = desc.depth = 8;
        desc.mipmapLevelCount = 2;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:desc];
        id<MTLTexture> mip = [tex newTextureViewWithPixelFormat:tex.pixelFormat textureType:MTLTextureType3D
                                                        levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        if (check(tex != nil && mip != nil && mip.depth == 4, "create 3D mip view")) return 1;

        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = mip;
        NvnTextureView view = {.setmask = 2, .min_layer = 7, .num_layers = 1};
        metal_set_3d_render_plane(pass.colorAttachments[0], &view);
        if (check(pass.colorAttachments[0].depthPlane == 3, "clamp plane to mip depth")) return 1;
        view.setmask = 0;
        metal_set_3d_render_plane(pass.colorAttachments[0], &view);
        if (check(pass.colorAttachments[0].depthPlane == 0, "default plane without layer override")) return 1;
        pass.colorAttachments[0].depthPlane = 3;
        metal_set_3d_render_plane(pass.colorAttachments[0], NULL);
        if (check(pass.colorAttachments[0].depthPlane == 0, "default plane without view")) return 1;
        MTLTextureDescriptor *desc2d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:8 height:8 mipmapped:NO];
        pass.colorAttachments[0].texture = [dev newTextureWithDescriptor:desc2d];
        pass.colorAttachments[0].depthPlane = 2;
        metal_set_3d_render_plane(pass.colorAttachments[0], &view);
        if (check(pass.colorAttachments[0].depthPlane == 2, "leave 2D attachments unchanged")) return 1;

        uint32_t zero[512] = {0};
        [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0
                 withBytes:zero bytesPerRow:32 bytesPerImage:256];
        [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:1 slice:0
                 withBytes:zero bytesPerRow:16 bytesPerImage:64];
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int z = 0; z < 8; z++) {
            pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = tex;
            view = (NvnTextureView){.setmask = 2, .min_layer = z, .num_layers = 1};
            metal_set_3d_render_plane(pass.colorAttachments[0], &view);
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, (z + 1) / 8.0, 1);
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        }
        pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = mip;
        view = (NvnTextureView){.setmask = 3, .base_level = 1, .num_levels = 1, .min_layer = 3, .num_layers = 1};
        metal_set_3d_render_plane(pass.colorAttachments[0], &view);
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];

        id<MTLBuffer> data = [dev newBufferWithLength:20480 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(8, 8, 8) toBuffer:data destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:2048];
        [blit copyFromTexture:tex sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(4, 4, 4) toBuffer:data destinationOffset:16384
        destinationBytesPerRow:256 destinationBytesPerImage:1024];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "Metal command failed: %s\n", cb.error.localizedDescription.UTF8String);
            return 1;
        }
        uint32_t previous = 0;
        for (int z = 0; z < 8; z++) {
            uint32_t value = *(uint32_t *)((uint8_t *)data.contents + 2048 * z);
            if (check(value > previous, "each 3D plane retains its own color")) return 1;
            previous = value;
        }
        for (int z = 0; z < 4; z++) {
            uint32_t value = *(uint32_t *)((uint8_t *)data.contents + 16384 + 1024 * z);
            if (check(z == 3 ? value != 0 : value == 0, "mip view writes only selected plane")) return 1;
        }
        puts("Metal 3D render-view tests passed");
    }
    return 0;
}
