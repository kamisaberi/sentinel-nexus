#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace sentinel::nexus::core {

enum class SoarAction : uint8_t {
    ALLOW = 0,
    BLOCK_INLINE = 1,
    REDIRECT_HONEYNET = 2,
    BLOCK_AND_REDIRECT = 3,
    ISOLATE_ACTUATOR = 4
};

struct SoarContext {
    uint32_t src_ipv4_be{0};
    uint16_t dst_port{0};
    uint8_t  severity{3};          // 1 = Critical, 2 = High, 3 = Medium/Info
    bool     is_critical_ot{false};
    float    anomaly_score{0.0f};
    std::string_view protocol{"unknown"};
};

struct SoarDecision {
    SoarAction action{SoarAction::ALLOW};
    bool       enforced_inline{false};
    bool       honeynet_diverted{false};
    uint64_t   latency_ns{0};
};

// Zero-heap synchronous C++20 SOAR dispatcher (no subprocess or HTTP webhook overhead)
class SoarDispatcher {
public:
    using InlineEnforceFn = bool (*)(const SoarContext&, void*) noexcept;

    SoarDispatcher() = default;

    void set_block_callback(InlineEnforceFn fn, void* user_ctx = nullptr) noexcept {
        block_cb_.store(fn, std::memory_order_release);
        block_ctx_.store(user_ctx, std::memory_order_release);
    }

    void set_honeynet_callback(InlineEnforceFn fn, void* user_ctx = nullptr) noexcept {
        honeynet_cb_.store(fn, std::memory_order_release);
        honeynet_ctx_.store(user_ctx, std::memory_order_release);
    }

    [[nodiscard]] SoarDecision dispatch(const SoarContext& ctx, float block_threshold = 0.85f) noexcept {
        const auto t0 = std::chrono::steady_clock::now();

        SoarDecision out{};
        const float score = std::isfinite(ctx.anomaly_score) ? ctx.anomaly_score : 1.0f; // Fail-closed on NaN/Inf
        const bool must_block = (ctx.severity <= 1U) || (score >= block_threshold) ||
                                (ctx.is_critical_ot && score >= 0.65f);

        if (must_block) {
            out.action = (ctx.is_critical_ot && ctx.severity <= 1U)
                ? SoarAction::ISOLATE_ACTUATOR
                : SoarAction::BLOCK_INLINE;

            if (auto fn = block_cb_.load(std::memory_order_acquire)) {
                out.enforced_inline = fn(ctx, block_ctx_.load(std::memory_order_acquire));
            } else {
                // Fail-closed synchronous veto decision even when external hook is unbound
                out.enforced_inline = true;
            }

            if (ctx.is_critical_ot) {
                if (auto hfn = honeynet_cb_.load(std::memory_order_acquire)) {
                    out.honeynet_diverted = hfn(ctx, honeynet_ctx_.load(std::memory_order_acquire));
                    if (out.honeynet_diverted) {
                        out.action = SoarAction::BLOCK_AND_REDIRECT;
                        honeynet_count_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }

            if (out.enforced_inline) {
                blocked_count_.fetch_add(1, std::memory_order_relaxed);
            } else {
                leaked_count_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        const auto t1 = std::chrono::steady_clock::now();
        out.latency_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        total_dispatches_.fetch_add(1, std::memory_order_relaxed);
        last_latency_ns_.store(out.latency_ns, std::memory_order_relaxed);

        uint64_t prev_max = max_latency_ns_.load(std::memory_order_relaxed);
        while (out.latency_ns > prev_max &&
               !max_latency_ns_.compare_exchange_weak(prev_max, out.latency_ns, std::memory_order_relaxed)) {
        }

        return out;
    }

    uint64_t total_dispatches() const noexcept { return total_dispatches_.load(std::memory_order_relaxed); }
    uint64_t blocked_count() const noexcept { return blocked_count_.load(std::memory_order_relaxed); }
    uint64_t honeynet_count() const noexcept { return honeynet_count_.load(std::memory_order_relaxed); }
    uint64_t leaked_count() const noexcept { return leaked_count_.load(std::memory_order_relaxed); }
    uint64_t last_latency_ns() const noexcept { return last_latency_ns_.load(std::memory_order_relaxed); }
    uint64_t max_latency_ns() const noexcept { return max_latency_ns_.load(std::memory_order_relaxed); }

private:
    std::atomic<InlineEnforceFn> block_cb_{nullptr};
    std::atomic<void*> block_ctx_{nullptr};
    std::atomic<InlineEnforceFn> honeynet_cb_{nullptr};
    std::atomic<void*> honeynet_ctx_{nullptr};

    std::atomic<uint64_t> total_dispatches_{0};
    std::atomic<uint64_t> blocked_count_{0};
    std::atomic<uint64_t> honeynet_count_{0};
    std::atomic<uint64_t> leaked_count_{0};
    std::atomic<uint64_t> last_latency_ns_{0};
    std::atomic<uint64_t> max_latency_ns_{0};
};

} // namespace sentinel::nexus::core