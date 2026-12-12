#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/nvn/metal_vertex.h"

static int test_stride(id<MTLDevice> dev, id<MTLLibrary> lib, uint32_t stride, MTLVertexFormat format) {
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = format;
    vd.attributes[0].bufferIndex = 0;
    metal_set_vertex_stream_layout(vd.layouts[0], stride, 0);

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vertex_main"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fragment_main"];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *err = nil;
    id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pipeline) {
        fprintf(stderr, "stride %u pipeline failed: %s\n", stride, err.localizedDescription.UTF8String);
        return 1;
    }

    uint8_t bytes[32] = {0};
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t value = 40 + i;
        if (stride == 1) bytes[i] = (uint8_t)value;
        else if (stride == 2) { uint16_t v = value; memcpy(bytes + i * stride, &v, sizeof v); }
        else memcpy(bytes + i * stride, &value, sizeof value);
    }
    const uint16_t indices[] = {0, 1, 2, 0, 2, 3};
    id<MTLBuffer> vertices = [dev newBufferWithBytes:bytes length:sizeof bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> index = [dev newBufferWithBytes:indices length:sizeof indices options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    memset(output.contents, 0xff, output.length);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:8 height:8 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [dev newTextureWithDescriptor:td];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:vertices offset:0 atIndex:0];
    [enc setVertexBuffer:output offset:0 atIndex:1];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                  indexBuffer:index indexBufferOffset:0 instanceCount:1 baseVertex:3 baseInstance:0];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "stride %u GPU command failed: %s\n", stride, cb.error.localizedDescription.UTF8String);
        return 1;
    }
    const uint32_t *actual = output.contents;
    for (uint32_t i = 3; i <= 6; i++) {
        if (actual[i] != 40 + i) {
            fprintf(stderr, "stride %u vertex %u: expected %u, got %u\n", stride, i, 40 + i, actual[i]);
            return 1;
        }
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return 1; }
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct In { uint value [[attribute(0)]]; };\n"
            "vertex float4 vertex_main(In in [[stage_in]], uint vid [[vertex_id]], "
            "device atomic_uint *out [[buffer(1)]]) {\n"
            "  atomic_store_explicit(&out[vid], in.value, memory_order_relaxed);\n"
            "  return float4(0, 0, 0, 1);\n}\n"
            "fragment float4 fragment_main() { return float4(1); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "Metal shader failed: %s\n", err.localizedDescription.UTF8String); return 1; }
        if (test_stride(dev, lib, 1, MTLVertexFormatUChar) ||
            test_stride(dev, lib, 2, MTLVertexFormatUShort) ||
            test_stride(dev, lib, 4, MTLVertexFormatUInt)) return 1;

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        metal_set_vertex_stream_layout(vd.layouts[0], 0, 0);
        if (vd.layouts[0].stepFunction != MTLVertexStepFunctionConstant ||
            vd.layouts[0].stepRate != 0 || vd.layouts[0].stride != 16) {
            fprintf(stderr, "constant stream layout changed\n"); return 1;
        }
        metal_set_vertex_stream_layout(vd.layouts[1], 2, 3);
        if (vd.layouts[1].stepFunction != MTLVertexStepFunctionPerInstance ||
            vd.layouts[1].stepRate != 3 || vd.layouts[1].stride != 2) {
            fprintf(stderr, "instanced stream layout changed\n"); return 1;
        }
        puts("Metal vertex stride tests passed");
    }
    return 0;
}
