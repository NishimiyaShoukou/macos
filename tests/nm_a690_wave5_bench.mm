// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal tests/nm_a690_wave5_bench.mm -o /tmp/wave5
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const char *source = R"msl(
#include <metal_stdlib>
using namespace metal;
kernel void probe(device uint *p [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    // Last dword of each 16 KiB page, including the end of the BO.
    p[i * 4096 + 4095] ^= 0x5a5aa5a5u;
}
kernel void alu(device const float4 *src [[buffer(0)]], device float4 *dst [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    float4 x = src[i];
    for (uint j = 0; j < 256; ++j) x = fma(x, float4(0.9999f), float4(0.001f));
    dst[i] = x;
}
kernel void streamCopy(device const uint4 *src [[buffer(0)]], device uint4 *dst [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
    dst[i] = src[i];
}
kernel void ping(device uint *out [[buffer(0)]]) { out[0] += 1; }
kernel void decodeBlocks(texture2d<float> tex [[texture(0)]], device float4 *out [[buffer(0)]],
                         uint i [[thread_position_in_grid]]) {
    constexpr sampler s(coord::normalized, filter::nearest, address::clamp_to_edge);
    out[i] = tex.sample(s, (float2(i % 8, i / 8) + 0.5f) / 8.0f, level(0));
}
)msl";

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static constexpr NSUInteger MiB = 1u << 20;
using Clock = std::chrono::steady_clock;

static void require(bool ok, const char *label, NSError *err = nil) {
    if (ok) return;
    fprintf(stderr, "FAIL %s %s\n", label, err ? err.description.UTF8String : "");
    std::exit(1);
}

static id<MTLComputePipelineState> pipeline(NSString *name) {
    auto fn = [library newFunctionWithName:name];
    require(fn != nil, name.UTF8String);
    NSError *err = nil;
    auto p = [dev newComputePipelineStateWithFunction:fn error:&err];
    require(p != nil, name.UTF8String, err);
    printf("%s SIMD=%lu maxTG=%lu\n", name.UTF8String, p.threadExecutionWidth,
           p.maxTotalThreadsPerThreadgroup);
    return p;
}

static id<MTLBuffer> shared(NSUInteger n) {
    auto b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    require(b.contents && b.length == n, "shared allocation/mapping");
    return b;
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "GPU execution", cb.error);
}

static bool largeBuffer(bool required) {
    constexpr NSUInteger bytes = 512 * MiB, page = 16384;
    // The default suite can still exercise textures and dispatch on smaller devices.
    const NSUInteger limit = dev.maxBufferLength;
    if (limit < bytes) {
        fprintf(required ? stderr : stdout, "%s 512 MiB buffer requires maxBufferLength >= 512 MiB (device: %lu MiB)\n",
                required ? "FAIL" : "SKIP", limit / MiB);
        return !required;
    }
    auto p = pipeline(@"probe");
    auto b = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!b.contents || b.length != bytes) {
        fprintf(stderr, "FAIL 512 MiB shared BO allocation/mapping\n");
        return false;
    }
    auto *v = static_cast<uint32_t *>(b.contents);
    bool ok = true;
    for (NSUInteger chunk : {64 * MiB, bytes}) {
        for (NSUInteger i = 0; i < bytes / page; ++i)
            v[i * 4096 + 4095] = 0xc0010000u + uint32_t(i);
        auto cb = [queue commandBuffer];
        auto enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:p];
        for (NSUInteger off = 0; off < bytes; off += chunk) {
            [enc setBuffer:b offset:off atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(chunk / page / 64, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        [enc endEncoding];
        finish(cb);
        NSUInteger errors = 0;
        for (NSUInteger i = 0; i < bytes / page; ++i) {
            uint32_t got = v[i * 4096 + 4095];
            if (got == ((0xc0010000u + uint32_t(i)) ^ 0x5a5aa5a5u)) continue;
            if (errors++ == 0)
                fprintf(stderr, "first mismatch at byte %lu, got %08x\n", (i + 1) * page - 4, got);
        }
        printf("%s 512 MiB, %lu MiB per dispatch, bad pages=%lu\n",
               errors ? "FAIL" : "PASS", chunk / MiB, errors);
        ok &= !errors;
    }
    return ok;
}

// Wall time includes encoding, submission and completion. Do not assume GPU timestamps exist.
static double medianSeconds(id<MTLComputePipelineState> p, id<MTLBuffer> a, id<MTLBuffer> b,
                            NSUInteger threads, unsigned repeats) {
    const NSUInteger width = threads == 1 ? 1 : 128;
    require(p.maxTotalThreadsPerThreadgroup >= width && !(threads % width), "threadgroup");
    double seconds[9];
    for (int r = -2; r < 9; ++r) @autoreleasepool {
        auto start = Clock::now();
        auto cb = [queue commandBuffer];
        auto enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:p];
        [enc setBuffer:a offset:0 atIndex:0];
        if (b) [enc setBuffer:b offset:0 atIndex:1];
        for (unsigned j = 0; j < repeats; ++j)
            [enc dispatchThreadgroups:MTLSizeMake(threads / width, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
        [enc endEncoding];
        finish(cb);
        if (r >= 0) seconds[r] = std::chrono::duration<double>(Clock::now() - start).count();
    }
    std::sort(seconds, seconds + 9);
    return seconds[4];
}

static void performance() {
    auto ticks = shared(4096);
    auto counter = static_cast<uint32_t *>(ticks.contents);
    *counter = 0;
    auto ping = pipeline(@"ping");
    const double one = medianSeconds(ping, ticks, nil, 1, 1);
    const double batch = medianSeconds(ping, ticks, nil, 1, 64);
    require(*counter == 11 * 65, "ordered ping read/modify/write");
    printf("dispatch wall %.2f us single, %.2f us/dispatch batched x64\n", one * 1e6, batch * 1e6 / 64);

    constexpr NSUInteger n = 32 * MiB, lanes = 262144;
    auto a = shared(n), b = shared(n);
    auto *x = static_cast<float *>(a.contents), *y = static_cast<float *>(b.contents);
    for (NSUInteger i = 0; i < n / 4; ++i) x[i] = float(i % 251) / 256.0f;
    const double math = medianSeconds(pipeline(@"alu"), a, b, lanes, 1);
    for (NSUInteger i = 0; i < lanes * 4; i += 7919) {
        float ref = x[i];
        for (unsigned j = 0; j < 256; ++j) ref = std::fma(ref, 0.9999f, 0.001f);
        require(std::fabs(ref - y[i]) < 0.0001f, "FP32 FMA");
    }
    const double copy = medianSeconds(pipeline(@"streamCopy"), a, b, n / 16, 1);
    require(!std::memcmp(a.contents, b.contents, n), "copy bytes");
    printf("effective FP32 %.2f GFLOP/s, copy R+W %.2f GB/s\n",
           double(lanes) * 4 * 256 * 2 / math / 1e9, 2.0 * n / copy / 1e9);
}

static bool sample(id<MTLComputePipelineState> p, MTLPixelFormat fmt, const char *name) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:8 height:8 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    auto tex = [dev newTextureWithDescriptor:d];
    if (!tex) {
        fprintf(stderr, "FAIL %s texture creation\n", name);
        return false;
    }
    const bool astc = fmt == MTLPixelFormatASTC_4x4_LDR;
    const bool eac = fmt == MTLPixelFormatEAC_R11Unorm;
    const NSUInteger block = astc ? 16 : 8;
    uint8_t data[64] = {};
    for (unsigned j = 0; j < 4; ++j) {
        auto *q = data + j * block;
        const bool high = j == 1 || j == 2;
        if (astc) { // LDR void-extent blocks, opaque red or green
            std::memset(q, 0xff, 8);
            q[0] = 0xfc; q[1] = 0xfd;
            std::memset(q + (high ? 10 : 8), 0xff, 2);
            q[14] = q[15] = 0xff;
        } else if (eac) {
            q[0] = high ? 192 : 64; // multiplier 0, table 0, selector 0
        } else {
            q[high ? 1 : 0] = 0xff; // ETC2 individual mode, both subblocks equal
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:data bytesPerRow:block * 2];
    auto out = shared(64 * 16);
    auto cb = [queue commandBuffer];
    auto enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:p];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    finish(cb);
    auto *v = static_cast<float *>(out.contents);
    for (unsigned i = 0; i < 64; ++i) {
        const bool high = ((i % 8) >= 4) != (i >= 32);
        const float expected[] = {eac ? (high ? .75f : .25f) : float(!high),
                                  float(!eac && high), 0, 1};
        for (unsigned c = 0; c < 4; ++c)
            if (!(std::fabs(v[4 * i + c] - expected[c]) < .015f)) {
                fprintf(stderr, "FAIL %s pixel=%u channel=%u got=%f\n", name, i, c, v[4 * i + c]);
                return false;
            }
    }
    printf("PASS %s sampling\n", name);
    return true;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 2 || (argc == 2 && strcmp(argv[1], "buffer") &&
                         strcmp(argv[1], "perf") && strcmp(argv[1], "textures"))) {
            fprintf(stderr, "usage: %s [buffer|perf|textures]\n", argv[0]);
            return 2;
        }
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        require(queue != nil, "Metal device/queue");
        printf("%s maxBufferLength=%lu MiB Apple2=%d Apple3=%d\n", dev.name.UTF8String,
               dev.maxBufferLength / MiB, [dev supportsFamily:MTLGPUFamilyApple2],
               [dev supportsFamily:MTLGPUFamilyApple3]);
        NSError *err = nil;
        library = [dev newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&err];
        require(library != nil, "MSL compile", err);
        bool ok = true;
        if (argc == 1 || !strcmp(argv[1], "buffer")) @autoreleasepool { ok &= largeBuffer(argc == 2); }
        if (argc == 1 || !strcmp(argv[1], "perf")) @autoreleasepool { performance(); }
        if (argc == 1 || !strcmp(argv[1], "textures")) {
            auto p = pipeline(@"decodeBlocks");
            ok &= sample(p, MTLPixelFormatASTC_4x4_LDR, "ASTC LDR");
            ok &= sample(p, MTLPixelFormatETC2_RGB8, "ETC2 RGB8");
            ok &= sample(p, MTLPixelFormatEAC_R11Unorm, "EAC R11");
        }
        return ok ? 0 : 1;
    }
}
