#include <cmath>
#include <iostream>
#include <limits>
#include <string>

#include "core/SoarDispatcher.hpp"
#include "intelligence/MitreAggregator.hpp"

#define REQUIRE(cond)                                                              \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " #cond << std::endl;   \
            return 1;                                                              \
        }                                                                          \
    } while (0)

namespace {
    struct HookState {
        int block_calls{0};
        int honeynet_calls{0};
    };

    bool hook_block(const sentinel::nexus::core::SoarContext&, void* user_ctx) noexcept {
        if (user_ctx) {
            static_cast<HookState*>(user_ctx)->block_calls++;
        }
        return true;
    }

    bool hook_honeynet(const sentinel::nexus::core::SoarContext&, void* user_ctx) noexcept {
        if (user_ctx) {
            static_cast<HookState*>(user_ctx)->honeynet_calls++;
        }
        return true;
    }
} // namespace

int main() {
    std::cout << "========================================================\n"
              << "  SENTINEL-NEXUS PACKAGE C4 & C5 VERIFICATION SUITE\n"
              << "========================================================\n";

    // --- Package C4: Multi-Stage Kill-Chain Compression & Critical OT Preservation ---
    auto& agg = sentinel::nexus::intelligence::MitreAggregator::instance();
    agg.reset_incidents();

    for (int i = 0; i < 100; ++i) {
        agg.record_correlated_alert(
            "ModbusTCP", "Impact/Unauthorized-Modbus-Write",
            "10.10.1.99", "10.10.2.10", 502,
            (i % 2 == 0) ? "MODBUS FC06 Unauthorized Write" : "MODBUS TCP Invalid Checksum",
            2);
    }
    // Single-packet critical DNP3 alert must NEVER be dropped by compression
    agg.record_correlated_alert(
        "DNP3", "Impair-Process-Control/DNP3-Operate",
        "10.10.1.77", "10.10.2.20", 20000,
        "DNP3 \"Operate\" Single-Packet Exploit",
        1);

    REQUIRE(agg.total_raw_alerts() == 101);
    REQUIRE(agg.incident_count() == 2);
    REQUIRE(agg.compression_ratio() > 50.0);

    const auto summaries = agg.snapshot_incidents();
    bool saw_modbus = false;
    bool saw_dnp3 = false;
    for (const auto& s : summaries) {
        if (s.zone == "ModbusTCP") {
            saw_modbus = true;
            REQUIRE(s.raw_alerts_compressed == 100);
            REQUIRE(s.critical_ot_preserved == true);
            REQUIRE(std::abs(s.sig_shannon_entropy - 1.0) < 1e-6);
            REQUIRE(s.top_signatures.size() == 2);
        } else if (s.zone == "DNP3") {
            saw_dnp3 = true;
            REQUIRE(s.raw_alerts_compressed == 1);
            REQUIRE(s.critical_ot_preserved == true);
            REQUIRE(s.sig_shannon_entropy == 0.0);
        }
    }
    REQUIRE(saw_modbus && saw_dnp3);

    const std::string inc_json = agg.generate_incidents_json();
    REQUIRE(inc_json.find("\\\"Operate\\\"") != std::string::npos);

    // Ensure backward-compatible record_attack() continues populating both structures
    agg.record_attack(::sentinel::nexus::THREAT_SCADA_ANOMALY, "192.168.50.5");
    REQUIRE(agg.generate_matrix_json().find("T0855") != std::string::npos);
    REQUIRE(agg.incident_count() == 3);
    std::cout << "[PASS] Package C4: Kill-chain compression, DNP3 1-pkt preservation, entropy & JSON escaping.\n";

    // --- Package C5: Synchronous Zero-Heap C++20 SOAR Action Dispatcher ---
    sentinel::nexus::core::SoarDispatcher dispatcher;
    HookState hs{};
    dispatcher.set_block_callback(&hook_block, &hs);
    dispatcher.set_honeynet_callback(&hook_honeynet, &hs);

    // 1. Benign flow passes cleanly
    sentinel::nexus::core::SoarContext benign_ctx{};
    benign_ctx.dst_port = 502;
    benign_ctx.severity = 3;
    benign_ctx.is_critical_ot = true;
    benign_ctx.anomaly_score = 0.12f;
    benign_ctx.protocol = "modbus";
    const auto d_allow = dispatcher.dispatch(benign_ctx);
    REQUIRE(d_allow.action == sentinel::nexus::core::SoarAction::ALLOW);
    REQUIRE(d_allow.enforced_inline == false);

    // 2. Critical OT exploit triggers inline veto + HoneyNet redirection (0% leaked)
    sentinel::nexus::core::SoarContext ot_atk{};
    ot_atk.dst_port = 2404;
    ot_atk.severity = 1;
    ot_atk.is_critical_ot = true;
    ot_atk.anomaly_score = 0.96f;
    ot_atk.protocol = "iec104";
    const auto d_ot = dispatcher.dispatch(ot_atk);
    REQUIRE(d_ot.enforced_inline == true);
    REQUIRE(d_ot.honeynet_diverted == true);
    REQUIRE(d_ot.action == sentinel::nexus::core::SoarAction::BLOCK_AND_REDIRECT);

    // 3. NaN anomaly score fails closed
    sentinel::nexus::core::SoarContext nan_ctx{};
    nan_ctx.severity = 3;
    nan_ctx.is_critical_ot = false;
    nan_ctx.anomaly_score = std::numeric_limits<float>::quiet_NaN();
    const auto d_nan = dispatcher.dispatch(nan_ctx);
    REQUIRE(d_nan.enforced_inline == true);
    REQUIRE(d_nan.action == sentinel::nexus::core::SoarAction::BLOCK_INLINE);

    REQUIRE(dispatcher.total_dispatches() == 3);
    REQUIRE(dispatcher.blocked_count() == 2);
    REQUIRE(dispatcher.honeynet_count() == 1);
    REQUIRE(dispatcher.leaked_count() == 0);
    REQUIRE(hs.block_calls == 2);
    REQUIRE(hs.honeynet_calls == 1);

    std::cout << "[PASS] Package C5: Synchronous SOAR inline veto, HoneyNet diversion, NaN fail-closed (0 leaked).\n";
    return 0;
}