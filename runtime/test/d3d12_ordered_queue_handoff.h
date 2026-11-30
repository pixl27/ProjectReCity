#pragma once

#include "d3d12_copy_compare.h"

#include <span>

namespace quad_queue_detail {

inline std::string execute(copycmp::Run& run, std::span<ID3D12CommandList* const> lists,
                           ID3D12CommandList* observer) {
    if (lists.size() < 2) return "queue handoff requires at least two command lists";

    copycmp::Run consumer;
    consumer.device = run.device;
    consumer.ours = run.ours;

    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (const HRESULT hr = run.device->CreateCommandQueue(&desc, IID_PPV_ARGS(&consumer.queue.p)); FAILED(hr))
        return "CreateCommandQueue (Q1) failed 0x" + copycmp::Run::hex(hr);
    if (const HRESULT hr = run.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&consumer.fence.p));
        FAILED(hr))
        return "CreateFence (Q1) failed 0x" + copycmp::Run::hex(hr);

    copycmp::Run* queues[] = {&run, &consumer};
    const char* backend = run.ours ? "layer" : "native";
    const bool trace = observer == nullptr;
    unsigned last_queue = 0;
    std::string error;
    for (size_t i = 0; i < lists.size(); ++i) {
        const unsigned incoming = unsigned(i % 2);
        auto& current = *queues[incoming];
        if (i != 0) {
            auto& outgoing = *queues[last_queue];
            if (const HRESULT hr = outgoing.queue->Signal(outgoing.fence.p, ++outgoing.value); FAILED(hr)) {
                error = "Signal (Q" + std::to_string(last_queue) + ") failed 0x" + copycmp::Run::hex(hr);
                break;
            }
            if (trace) std::printf("feedback %s Q%u Signal fence %llu\n", backend, last_queue,
                                   static_cast<unsigned long long>(outgoing.value));
            if (const HRESULT hr = current.queue->Wait(outgoing.fence.p, outgoing.value); FAILED(hr)) {
                error = "Wait (Q" + std::to_string(incoming) + ") failed 0x" + copycmp::Run::hex(hr);
                break;
            }
            if (trace) std::printf("feedback %s Q%u GPU Wait on Q%u fence %llu\n", backend, incoming, last_queue,
                                   static_cast<unsigned long long>(outgoing.value));
        }

        // A successful queue wait puts all earlier submissions before this queue's completion signal.
        last_queue = incoming;
        error = current.execute(1, lists.data() + i);
        if (!error.empty()) {
            error = "pass " + std::to_string(i + 1) + " on Q" + std::to_string(incoming) + ": " + error;
            break;
        }
        if (trace) std::printf("feedback %s Q%u Execute pass %zu\n", backend, incoming, i + 1);
    }

    auto& tail = *queues[last_queue];
    if (error.empty() && observer) error = tail.execute(1, &observer);

    if (const HRESULT hr = tail.queue->Signal(tail.fence.p, ++tail.value); FAILED(hr)) {
        if (!error.empty()) error += "; ";
        return error + "final Signal (Q" + std::to_string(last_queue) + ") failed 0x" + copycmp::Run::hex(hr);
    }
    if (trace) std::printf("feedback %s Q%u Signal fence %llu, final CPU wait\n", backend, last_queue,
                           static_cast<unsigned long long>(tail.value));
    if (const auto wait_error = tail.wait_for_fence(); !wait_error.empty()) {
        if (!error.empty()) error += "; ";
        error += wait_error;
    }
    return error;
}

}  // namespace quad_queue_detail

inline std::string execute_quad_handoff(copycmp::Run& run, ID3D12CommandList* first,
                                        ID3D12CommandList* second, ID3D12CommandList* observer) {
    ID3D12CommandList* draws[] = {first, second};
    return quad_queue_detail::execute(run, draws, observer);
}

inline std::string execute_quad_feedback_queues(copycmp::Run& run, std::span<ID3D12CommandList* const> lists) {
    return quad_queue_detail::execute(run, lists, nullptr);
}
