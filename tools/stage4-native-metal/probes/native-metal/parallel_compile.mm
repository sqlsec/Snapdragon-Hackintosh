// On-device correctness and timing probe. Run as a separate process with
// NATIVE_METAL_CACHE_DIR set to a new temporary directory for each build.
// xcrun clang++ -std=c++17 -O2 -fobjc-arc parallel_compile.mm -framework Metal -framework Foundation -o parallel_compile
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {
constexpr unsigned lanes = 8;
constexpr unsigned elements = 128;

struct Batch {
    std::mutex lock;
    std::condition_variable signal;
    bool start = false;
    unsigned ready = 0;
    unsigned done = 0;
    __strong id<MTLComputePipelineState> results[lanes] = {};

    void finish(unsigned lane, id<MTLComputePipelineState> pipeline)
    {
        std::lock_guard<std::mutex> guard(lock);
        results[lane] = pipeline;
        ++done;
        signal.notify_all();
    }
};

bool run(id<MTLDevice> device, id<MTLCommandQueue> queue, unsigned round, unsigned mode)
{
    using namespace std::chrono;
    const bool identical = mode & 1;
    const bool async = mode & 2;
    const unsigned seed = 135713 + (round * 4 + mode) * 171;
    NSMutableString *src = [NSMutableString stringWithString:
        @"#include <metal_stdlib>\nusing namespace metal;\n"];
    for (unsigned j = 0; j < lanes; ++j)
        [src appendFormat:@"kernel void test%u(device uint *out [[buffer(0)]], "
                           "uint x [[thread_position_in_grid]]) {out[x]=x*%uu+%uu;}\n",
                           j, j + 2, seed + j];
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&error];
    if (!lib) return false;
    __strong id<MTLFunction> functions[lanes] = {};
    for (unsigned lane = 0; lane < lanes; ++lane) {
        NSString *name = [NSString stringWithFormat:@"test%u", identical ? 0u : lane];
        functions[lane] = [lib newFunctionWithName:name];
        if (!functions[lane]) return false;
    }

    Batch batch;
    std::vector<std::thread> pool;
    for (unsigned lane = 0; lane < lanes; ++lane) {
        pool.emplace_back([&, lane] {
            @autoreleasepool {
                id<MTLFunction> fn = functions[lane];
                {
                    std::unique_lock<std::mutex> guard(batch.lock);
                    ++batch.ready;
                    batch.signal.notify_all();
                    batch.signal.wait(guard, [&] { return batch.start; });
                }
                if (async) {
                    Batch *target = &batch;
                    [device newComputePipelineStateWithFunction:fn
                        completionHandler:^(id<MTLComputePipelineState> p, NSError *e) {
                            target->finish(lane, e ? nil : p);
                        }];
                } else {
                    NSError *err = nil;
                    id<MTLComputePipelineState> p = [device newComputePipelineStateWithFunction:fn error:&err];
                    batch.finish(lane, err ? nil : p);
                }
            }
        });
    }
    std::unique_lock<std::mutex> guard(batch.lock);
    batch.signal.wait(guard, [&] { return batch.ready == lanes; });
    auto start = steady_clock::now();
    batch.start = true;
    batch.signal.notify_all();
    if (!batch.signal.wait_for(guard, seconds(20), [&] { return batch.done == lanes; }))
        std::_Exit(3); // A callback may still hold a pointer to batch.
    double ms = duration<double, std::milli>(steady_clock::now() - start).count();
    guard.unlock();
    for (auto &worker : pool) worker.join();

    unsigned wrong = 0;
    for (unsigned lane = 0; lane < lanes; ++lane) {
        id<MTLBuffer> out = [device newBufferWithLength:elements * sizeof(unsigned)
                                               options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!out.contents || !enc || !batch.results[lane]) return false;
        [enc setComputePipelineState:batch.results[lane]];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(elements / 64, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        unsigned j = identical ? 0 : lane;
        for (unsigned k = 0; k < elements; ++k)
            wrong += static_cast<unsigned *>(out.contents)[k] != k * (j + 2) + seed + j;
    }
    std::printf("%u,%u,%u,%.6f,%u\n", round, unsigned(async), unsigned(identical), ms, wrong);
    return !wrong;
}
} // namespace

int main()
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) return 2;
        std::puts("round,async,identical,ms,wrong");
        // Round zero warms the process. MSL compilation and GPU validation
        // are outside the timed region. Each batch uses a different library.
        for (unsigned round = 0; round <= 5; ++round)
            for (unsigned mode = 0; mode < 4; ++mode)
                @autoreleasepool {
                    if (!run(device, queue, round, mode)) return 1;
                }
        return 0;
    }
}
