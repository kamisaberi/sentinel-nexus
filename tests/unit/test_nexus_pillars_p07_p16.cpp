#include "core/NexusCenturyPillars.hpp"

#include <iostream>
#include <limits>

#define REQUIRE(cond)                                                            \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " #cond << std::endl;  \
            return 1;                                                            \
        }                                                                        \
    } while (0)

int main() {
    using sentinel::nexus::core::NexusCenturyPillars;
    const double qnan = std::numeric_limits<double>::quiet_NaN();

    std::cout << "=================================================================\n"
              << "  SENTINEL-NEXUS NATIVE PILLARS P07 / P16 / P13 TEST SUITE\n"
              << "=================================================================\n";

    // 1. P07: zk-SLA salted hash commitment
    const auto c1 = NexusCenturyPillars::commit_sla(0.5, 25.0, "deadbeef01");
    const auto c2 = NexusCenturyPillars::commit_sla(0.5, 25.0, "deadbeef02");
    REQUIRE(c1.sla_satisfied && c1.commitment_hex.size() == 64U);
    REQUIRE(c2.sla_satisfied && c2.commitment_hex.size() == 64U);
    REQUIRE(c1.commitment_hex != c2.commitment_hex);

    REQUIRE(!NexusCenturyPillars::commit_sla(-0.01, 25.0, "s").sla_satisfied);
    REQUIRE(!NexusCenturyPillars::commit_sla(0.5, 120.0, "s").sla_satisfied);
    REQUIRE(!NexusCenturyPillars::commit_sla(qnan, 25.0, "s").sla_satisfied);
    REQUIRE(!NexusCenturyPillars::commit_sla(0.5, 25.0, "s", qnan).sla_satisfied);

    // 2. P16: Actuarial PML / OpVaR 99% pricing (monotone decreasing in barrier margin)
    const auto q_high = NexusCenturyPillars::quote_cyber_risk(10e6, 0.0, 1.0);
    const auto q_safe = NexusCenturyPillars::quote_cyber_risk(10e6, 3.0, 1.0);
    const auto q_ext  = NexusCenturyPillars::quote_cyber_risk(10e6, 1000.0, 1.0);
    REQUIRE(q_high.valid && q_safe.valid && q_ext.valid);
    REQUIRE(q_safe.pml_usd < q_high.pml_usd);
    REQUIRE(q_high.opvar_99_usd <= 10e6 && q_safe.opvar_99_usd <= 10e6);
    REQUIRE(!NexusCenturyPillars::quote_cyber_risk(-1.0, 1.0, 1.0).valid);
    REQUIRE(!NexusCenturyPillars::quote_cyber_risk(1e6, qnan, 1.0).valid);
    REQUIRE(!NexusCenturyPillars::quote_cyber_risk(1e6, 1.0, 0.0).valid);

    // 3. P13: Fleet aBFT quorum safety + uint32 overflow protection
    REQUIRE(NexusCenturyPillars::verify_fleet_quorum(4U, 1U, 3U));
    REQUIRE(!NexusCenturyPillars::verify_fleet_quorum(3U, 1U, 3U));
    REQUIRE(!NexusCenturyPillars::verify_fleet_quorum(4U, 1U, 2U));
    REQUIRE(!NexusCenturyPillars::verify_fleet_quorum(4U, 1U, 5U));
    REQUIRE(!NexusCenturyPillars::verify_fleet_quorum(10U, UINT32_MAX, 5U));

    std::cout << "[PASS] sentinel-nexus native P07 (zk-SLA commit), P16 (PML/OpVaR) & P13 (quorum) verified.\n";
    return 0;
}