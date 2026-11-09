#pragma once

#if defined(SENTINEL_HAS_CENTURY_PILLARS)
#include <century/tier2_trust_transit_fab.hpp>
#include <century/tier4_planetary_infra.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace sentinel::nexus::core {

struct SlaAttestationResult {
    bool        sla_satisfied{false};
    std::string commitment_hex;
};

struct CyberRiskQuote {
    bool   valid{false};
    double pml_usd{0.0};
    double opvar_99_usd{0.0};
};

// Native sentinel-nexus integration for Pillars P07 (zk-SLA commitment), P16 (Actuarial PML/OpVaR) & P13 (Quorum)
class NexusCenturyPillars {
public:
    // P07: Salted SHA-256 hash-commitment SLA envelope (does not replace standalone zk-STARK prover)
    [[nodiscard]] static SlaAttestationResult commit_sla(
        double barrier_h,
        double latency_ns,
        const std::string& salt_hex,
        double max_latency_ns = 120.0)
    {
        SlaAttestationResult out{};
#if defined(SENTINEL_HAS_CENTURY_PILLARS)
        const auto res = sentinel::century::tier2::p07_commit_sla_attestation(
            barrier_h, latency_ns, salt_hex, max_latency_ns);
        out.sla_satisfied = res.sla_satisfied;
        out.commitment_hex = res.commitment_hex;
#else
        (void)salt_hex;
        out.sla_satisfied = std::isfinite(barrier_h) && std::isfinite(latency_ns) &&
                            std::isfinite(max_latency_ns) && max_latency_ns > 0.0 &&
                            barrier_h >= 0.0 && latency_ns >= 0.0 && latency_ns < max_latency_ns;
#endif
        return out;
    }

    // P16: Deterministic cyber-insurance PML / OpVaR 99% pricing from minimum CBF margin
    [[nodiscard]] static CyberRiskQuote quote_cyber_risk(
        double asset_value_usd,
        double min_barrier_h,
        double h_scale) noexcept
    {
        CyberRiskQuote out{};
#if defined(SENTINEL_HAS_CENTURY_PILLARS)
        const auto q = sentinel::century::tier4::p16_compute_actuarial_risk(
            asset_value_usd, min_barrier_h, h_scale);
        out.valid = q.valid;
        out.pml_usd = q.pml_usd;
        out.opvar_99_usd = q.opvar_99_usd;
#else
        if (!std::isfinite(asset_value_usd) || !std::isfinite(min_barrier_h) ||
            !std::isfinite(h_scale) || asset_value_usd < 0.0 || h_scale <= 0.0) {
            return out;
        }
        const double ratio = min_barrier_h / h_scale;
        const double bp = (ratio > 700.0) ? 0.0 : (ratio < -700.0) ? 1.0 : (1.0 / (1.0 + std::exp(ratio)));
        const double pml = asset_value_usd * bp;
        if (!std::isfinite(pml)) return out;
        out.valid = true;
        out.pml_usd = pml;
        out.opvar_99_usd = std::min(asset_value_usd, pml * 2.326347874);
#endif
        return out;
    }

    // P13: Fleet aBFT quorum safety predicate (n >= 3f + 1, ack >= 2f + 1, overflow-safe)
    [[nodiscard]] static bool verify_fleet_quorum(
        uint32_t total_nodes,
        uint32_t faulty_nodes,
        uint32_t ack_count) noexcept
    {
#if defined(SENTINEL_HAS_CENTURY_PILLARS)
        return sentinel::century::tier4::p13_abft_quorum_safe(total_nodes, faulty_nodes, ack_count);
#else
        if (faulty_nodes > (UINT32_MAX - 1U) / 3U) return false;
        return total_nodes >= (3U * faulty_nodes + 1U) &&
               ack_count >= (2U * faulty_nodes + 1U) &&
               ack_count <= total_nodes;
#endif
    }
};

} // namespace sentinel::nexus::core