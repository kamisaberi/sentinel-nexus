#include "FleetServiceImpl.hpp"
#include "api/TelemetryStreamer.hpp"
#include "core/HybridPqcMesh.hpp"
#include "core/Logger.hpp"
#include "fleet/NodeRegistry.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sentinel::nexus::rpc
{
    namespace
    {
        int hex_nibble(char c) noexcept
        {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        }

        bool decode_hex(std::string_view hex, std::vector<uint8_t> &out)
        {
            out.clear();
            if (hex.empty() || (hex.size() % 2U) != 0U)
                return false;
            out.reserve(hex.size() / 2U);
            for (size_t i = 0; i < hex.size(); i += 2U)
            {
                const int hi = hex_nibble(hex[i]);
                const int lo = hex_nibble(hex[i + 1U]);
                if (hi < 0 || lo < 0)
                    return false;
                out.push_back(static_cast<uint8_t>((hi << 4U) | lo));
            }
            return true;
        }

        bool get_metadata_value(const grpc::ServerContext *ctx, std::string_view key, std::string &out)
        {
            if (!ctx)
                return false;
            const auto &meta = ctx->client_metadata();
            for (const auto &[k, v] : meta)
            {
                if (std::string_view(k.data(), k.size()) == key)
                {
                    out.assign(v.data(), v.size());
                    return true;
                }
            }
            return false;
        }
    } // namespace

    grpc::Status FleetServiceImpl::RegisterAppliance(grpc::ServerContext *context,
                                                     const ::sentinel::nexus::RegistrationRequest *request,
                                                     ::sentinel::nexus::RegistrationResponse *response)
    {
        if (request->identity().machine_uuid().empty() && request->identity().hostname().empty())
        {
            response->mutable_status()->set_success(false);
            response->mutable_status()->set_message("Invalid Hardware Identity.");
            response->mutable_status()->set_code(400);
            return grpc::Status::OK;
        }

        // Pillar P04: Optional Hybrid PQC (ED25519 + ML-DSA-65) enrollment attestation check
        std::string ed_pub_hex, dsa_pub_hex, ed_sig_hex, dsa_sig_hex;
        const bool has_ed_pub  = get_metadata_value(context, "x-sentinel-pqc-ed25519-pub-hex", ed_pub_hex);
        const bool has_dsa_pub = get_metadata_value(context, "x-sentinel-pqc-mldsa65-pub-hex", dsa_pub_hex);
        const bool has_ed_sig  = get_metadata_value(context, "x-sentinel-pqc-sig-ed25519-hex", ed_sig_hex);
        const bool has_dsa_sig = get_metadata_value(context, "x-sentinel-pqc-sig-mldsa65-hex", dsa_sig_hex);
        const bool any_pqc     = has_ed_pub || has_dsa_pub || has_ed_sig || has_dsa_sig;
        bool pqc_verified      = false;

        if (any_pqc)
        {
            core::HybridSigPublicBundle pub{};
            core::HybridSignature sig{};
            const std::string transcript = "SENTINEL-ENROLL|" +
                                           request->identity().machine_uuid() + "|" +
                                           request->identity().hostname() + "|" +
                                           request->identity().tpm_public_hash();
            const bool parsed_ok = has_ed_pub && has_dsa_pub && has_ed_sig && has_dsa_sig &&
                                   decode_hex(ed_pub_hex, pub.ed25519_spki_der) &&
                                   decode_hex(dsa_pub_hex, pub.mldsa65_spki_der) &&
                                   decode_hex(ed_sig_hex, sig.sig_ed25519) &&
                                   decode_hex(dsa_sig_hex, sig.sig_mldsa65);
            sig.ok = parsed_ok;

            if (!parsed_ok || !core::HybridPqcMesh::verify_hybrid(
                                  pub,
                                  std::span<const uint8_t>(
                                      reinterpret_cast<const uint8_t *>(transcript.data()),
                                      transcript.size()),
                                  sig))
            {
                NEXUS_LOG_CRIT("P04 Hybrid PQC enrollment verification FAILED for host: " +
                               request->identity().hostname());
                response->mutable_status()->set_success(false);
                response->mutable_status()->set_message("Hybrid PQC (ED25519+ML-DSA-65) attestation rejected.");
                response->mutable_status()->set_code(403);
                return grpc::Status::OK;
            }
            pqc_verified = true;
            NEXUS_LOG_INFO("P04 Hybrid PQC (ED25519+ML-DSA-65) attestation verified for host: " +
                           request->identity().hostname());
        }

        std::string assigned_id = fleet::NodeRegistry::instance().register_node(*request);

        response->mutable_status()->set_success(true);
        response->mutable_status()->set_message(
            pqc_verified ? "Appliance registered with P04 Hybrid PQC attestation."
                         : "Appliance registered successfully.");
        response->mutable_status()->set_code(200);
        response->set_node_id(assigned_id);
        response->set_heartbeat_interval_seconds(5);

        api::TelemetryStreamer::instance().broadcast_event(
            "heartbeat_sync",
            "{\"node_id\":\"" + assigned_id + "\",\"status\":\"ONLINE\",\"pqc_verified\":" +
                (pqc_verified ? "true" : "false") + "}");

        return grpc::Status::OK;
    }

    grpc::Status FleetServiceImpl::SendHeartbeat(grpc::ServerContext *context,
                                                 const ::sentinel::nexus::HeartbeatRequest *request,
                                                 ::sentinel::nexus::HeartbeatResponse *response)
    {
        (void)context;

        bool updated = fleet::NodeRegistry::instance().update_heartbeat(
            request->node_id(), request->metrics(), request->sensors());

        if (!updated)
        {
            response->set_acknowledged(false);
            response->set_config_drift_detected(true);
            return grpc::Status::OK;
        }

        response->set_acknowledged(true);
        response->set_config_drift_detected(false);
        response->set_model_update_available(false);

        return grpc::Status::OK;
    }

    grpc::Status FleetServiceImpl::DeregisterAppliance(grpc::ServerContext *context,
                                                       const ::sentinel::nexus::DeregistrationRequest *request,
                                                       ::sentinel::nexus::ResponseStatus *response)
    {
        (void)context;

        bool ok = fleet::NodeRegistry::instance().mark_node_offline(
            request->node_id(), request->reason());

        api::TelemetryStreamer::instance().broadcast_event(
            "heartbeat_sync", "{\"node_id\":\"" + request->node_id() + "\",\"status\":\"OFFLINE\"}");

        response->set_success(ok);
        response->set_message(ok ? "Node marked OFFLINE." : "Node ID not found.");
        response->set_code(ok ? 200 : 404);

        return grpc::Status::OK;
    }

} // namespace sentinel::nexus::rpc