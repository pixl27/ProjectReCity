#pragma once

#include "d3d12_copy_compare.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>

inline std::string execute_gated_quad_submits(copycmp::Run& run, ID3D12CommandList* first,
                                              ID3D12CommandList* second, ID3D12CommandList* observer) {
    copycmp::Ptr<ID3D12Fence> gate;
    if (const HRESULT hr = run.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.p)); FAILED(hr))
        return "create gate fence failed 0x" + copycmp::Run::hex(hr);

    // If a queue call synchronously waits for idle, open the gate from a thread that does not enter the queue.
    std::mutex gate_mutex;
    std::condition_variable_any gate_ready;
    bool watchdog_expired = false;
    std::jthread release_gate([&](std::stop_token stop) {
        std::unique_lock lock(gate_mutex);
        gate_ready.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
        watchdog_expired = !stop.stop_requested();
        const HRESULT hr = gate->Signal(1);
        if (FAILED(hr) || gate->GetCompletedValue() != 1) {
            // A live wait on an unsignalable gate can also deadlock queue destruction.
            std::fprintf(stderr, "gated quad: %s gate did not open after CPU signal (0x%08x)\n",
                         run.ours ? "layer" : "host", static_cast<unsigned>(hr));
            std::abort();
        }
    });

    std::string submit_error;
    bool final_signal_queued = false;
    UINT64 completed_while_closed = 0;
    const HRESULT wait_hr = run.queue->Wait(gate.p, 1);
    if (FAILED(wait_hr)) {
        submit_error = "queue wait on gate failed 0x" + copycmp::Run::hex(wait_hr);
    } else {
        submit_error = run.execute(1, &first);
        if (submit_error.empty()) submit_error = run.execute(1, &second);
        if (submit_error.empty()) submit_error = run.execute(1, &observer);

        // Drain any earlier submission before its command lists, resources and gate are released.
        const HRESULT signal_hr = run.queue->Signal(run.fence.p, ++run.value);
        final_signal_queued = SUCCEEDED(signal_hr);
        if (!final_signal_queued) {
            submit_error = "final queue signal failed 0x" + copycmp::Run::hex(signal_hr);
        } else {
            completed_while_closed = run.fence->GetCompletedValue();
        }
    }

    release_gate.request_stop();
    release_gate.join();
    if (final_signal_queued && !watchdog_expired) {
        std::printf("gated quad: %s final fence while gate closed was %llu (target %llu)\n",
                    run.ours ? "layer" : "host", static_cast<unsigned long long>(completed_while_closed),
                    static_cast<unsigned long long>(run.value));
    }
    std::string wait_error;
    if (final_signal_queued) wait_error = run.wait_for_fence();
    else if (SUCCEEDED(wait_hr)) wait_error = run.wait_for_queue();
    if (watchdog_expired) return "gate watchdog released the queue before the closed-gate check finished";
    if (!submit_error.empty() && !wait_error.empty()) return submit_error + "; drain failed: " + wait_error;
    if (!submit_error.empty()) return submit_error;
    if (!wait_error.empty()) return wait_error;
    if (completed_while_closed >= run.value) return "final fence reached its target while the gate was closed";
    return {};
}
