#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "intelligence.pb.h"

namespace sentinel::nexus::intelligence {

struct MitreStat {
    std::string technique_id;
    std::string name;
    std::string tactic;
    uint64_t occurrences;
};

struct CorrelatedIncident {
    std::string incident_id;
    std::string zone;
    std::string tactic;
    uint64_t raw_alert_count{0};
    uint8_t min_severity{3};
    bool critical_ot_preserved{false};
    std::unordered_set<std::string> src_hosts;
    std::unordered_set<std::string> dst_hosts;
    std::unordered_set<uint16_t> dst_ports;
    std::unordered_map<std::string, uint64_t> signature_counts;
};

struct CorrelatedIncidentSummary {
    std::string incident_id;
    std::string zone;
    std::string tactic;
    uint64_t raw_alerts_compressed{0};
    size_t unique_src_hosts{0};
    size_t unique_dst_hosts{0};
    double sig_shannon_entropy{0.0};
    bool critical_ot_preserved{false};
    std::vector<std::string> top_signatures;
};

class MitreAggregator {
public:
    static MitreAggregator& instance() {
        static MitreAggregator inst;
        return inst;
    }

    void record_attack(::sentinel::nexus::ThreatType type, const std::string& attacker_ip);
    std::string generate_matrix_json() const;

    // Purely additive Package C4 multi-stage kill-chain compressor (zero-drop critical OT)
    void record_correlated_alert(
        const std::string& zone,
        const std::string& tactic,
        const std::string& src_ip,
        const std::string& dst_ip,
        uint16_t dst_port,
        const std::string& signature,
        uint8_t severity = 3);

    uint64_t total_raw_alerts() const;
    size_t incident_count() const;
    double compression_ratio() const;
    std::vector<CorrelatedIncidentSummary> snapshot_incidents() const;
    std::string generate_incidents_json() const;
    void reset_incidents();

private:
    MitreAggregator();

    mutable std::mutex mutex_;
    std::unordered_map<std::string, MitreStat> matrix_;
    std::unordered_map<std::string, CorrelatedIncident> incidents_;
    uint64_t total_raw_alerts_{0};
    uint64_t next_incident_seq_{1};
};

} // namespace sentinel::nexus::intelligence