#pragma once
#import <Metal/Metal.h>
#include <stdint.h>

static inline void metal_set_vertex_stream_layout(MTLVertexBufferLayoutDescriptor *layout,
                                                   uint32_t stride, uint32_t divisor) {
    if (!stride) {
        layout.stepFunction = MTLVertexStepFunctionConstant;
        layout.stepRate = 0;
        layout.stride = 16;
    } else {
        layout.stride = stride;
        if (divisor) {
            layout.stepFunction = MTLVertexStepFunctionPerInstance;
            layout.stepRate = divisor;
        }
    }
}
