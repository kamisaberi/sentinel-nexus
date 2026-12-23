#include "IntelligenceServiceImpl.hpp"
#include "core/Logger.hpp"
#include "core/SoarDispatcher.hpp"
#include "intelligence/IocBroadcaster.hpp"
#include "intelligence/MitreAggregator.hpp"

#include <arpa/inet.h>
#include <string>

namespace sentinel::nexus::rpc {

namespace {
    core::SoarDispatcher& soar_dispatcher() {
        static core::SoarDispatcher inst;
        return inst;
    }

    void process_live_threat(const ::sentinel::nexus::ThreatIndicator& threat) {
        std::string zone = "ENTERPRISE";
        std::string tactic = "Discovery";
        uint8_t severity = 2;
        bool is_critical_ot = false;

        switch (threat.type()) {
            case ::sentinel::nexus::THREAT_SCADA_ANOMALY:
                zone = "ICS_SCADA";
                tactic = "Impair-Process-Control/ICS";
                severity = 1;
                is_critical_ot = true;
                break;
            case ::sentinel::nexus::THREAT_C2_BEACON:
                zone = "C2_MESH";
                tactic = "Command-and-Control";
                severity = 1;
                break;
            case ::sentinel::nexus::THREAT_EXPLOIT_PAYLOAD:
                zone = "PERIMETER_EXPLOIT";
                tactic = "Initial-Access";
                severity = 1;
                break;
            case ::sentinel::nexus::THREAT_BRUTE_FORCE:
                zone = "CREDENTIAL_ACCESS";
                tactic = "Credential-Access";
                severity = 2;
                break;
            case ::sentinel::nexus::THREAT_PORT_SWEEP:
                zone = "RECON";
                tactic = "Discovery";
                severity = 3;
                break;
            default:
                break;
        }

        const uint16_t dst_port = static_cast<uint16_t>(threat.port() & 0xFFFFU);
        if (dst_port == 102U || dst_port == 502U || dst_port == 1502U ||
            dst_port == 2404U || dst_port == 20000U || dst_port == 44818U) {
            is_critical_ot = true;
        }

        // Package C4: Multi-stage kill-chain compression preserving 1-packet critical OT events
        intelligence::MitreAggregator::instance().record_correlated_alert(
            zone,
            tactic,
            threat.attacker_ip(),
            threat.origin_node_id(),
            dst_port,
            tactic + ":" + threat.origin_node_id(),
            severity);

        // Package C5: Zero-heap synchronous SOAR inline decision
        core::SoarContext sctx{};
        struct in_addr addr{};
        if (inet_pton(AF_INET, threat.attacker_ip().c_str(), &addr) == 1) {
            sctx.src_ipv4_be = addr.s_addr;
        }
        sctx.dst_port = dst_port;
        sctx.severity = severity;
        sctx.is_critical_ot = is_critical_ot;
        sctx.anomaly_score = threat.confidence();
        sctx.protocol = is_critical_ot ? "ot_ics" : "ip";
        (void)soar_dispatcher().dispatch(sctx);

        // Broadcast fleet-wide defense rule as before
        intelligence::IocBroadcaster::instance().broadcast_threat(threat);
    }
} // namespace

grpc::Status IntelligenceServiceImpl::SyncCollectiveImmunity(
    grpc::ServerContext* context,
    grpc::ServerReaderWriter<::sentinel::nexus::FleetDefenseRule, ::sentinel::nexus::ThreatIndicator>* stream) {
    (void)context;

    ::sentinel::nexus::ThreatIndicator incoming_threat;
    std::string assigned_node_id;

    if (stream->Read(&incoming_threat)) {
        assigned_node_id = incoming_threat.origin_node_id();
        intelligence::IocBroadcaster::instance().register_subscriber(assigned_node_id, stream);

        if (!incoming_threat.attacker_ip().empty()) {
            process_live_threat(incoming_threat);
        }

        while (stream->Read(&incoming_threat)) {
            if (!incoming_threat.attacker_ip().empty()) {
                process_live_threat(incoming_threat);
            }
        }
    }

    if (!assigned_node_id.empty()) {
        intelligence::IocBroadcaster::instance().unregister_subscriber(assigned_node_id);
    }

    return grpc::Status::OK;
}

} // namespace sentinel::nexus::rpc