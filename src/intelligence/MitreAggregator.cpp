#include "MitreAggregator.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace sentinel::nexus::intelligence {

namespace {
    bool is_critical_ics_port(uint16_t port) noexcept {
        switch (port) {
            case 102:   // Siemens S7Comm / IEC 61850
            case 502:   // Modbus TCP
            case 1502:  // Modbus/TLS / Triconex
            case 2404:  // IEC 60870-5-104
            case 20000: // IEEE 1815 DNP3
            case 44818: // EtherNet/IP
                return true;
            default:
                return false;
        }
    }

    std::string json_escape(const std::string& input) {
        std::string out;
        out.reserve(input.size() + 8);
        for (unsigned char c : input) {
            switch (c) {
                case '\"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        std::ostringstream hs;
                        hs << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
                        out += hs.str();
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
        return out;
    }

    std::string format_incident_id(uint64_t seq) {
        std::ostringstream ss;
        ss << "SENT-INC-" << std::setw(3) << std::setfill('0') << seq;
        return ss.str();
    }

    double compute_shannon_entropy(const std::unordered_map<std::string, uint64_t>& counts, uint64_t total) {
        if (total == 0) return 0.0;
        double entropy = 0.0;
        const double inv_total = 1.0 / static_cast<double>(total);
        for (const auto& [sig, cnt] : counts) {
            (void)sig;
            if (cnt == 0) continue;
            const double p = static_cast<double>(cnt) * inv_total;
            entropy -= p * std::log2(p);
        }
        return (entropy <= 1e-12) ? 0.0 : entropy;
    }

    std::vector<std::string> compute_top_k_signatures(
        const std::unordered_map<std::string, uint64_t>& counts,
        size_t k)
    {
        std::vector<std::pair<std::string, uint64_t>> items;
        items.reserve(counts.size());
        for (const auto& kv : counts) {
            items.push_back(kv);
        }
        const size_t limit = std::min(k, items.size());
        std::partial_sort(
            items.begin(),
            items.begin() + static_cast<std::ptrdiff_t>(limit),
            items.end(),
            [](const auto& a, const auto& b) {
                if (a.second != b.second) return a.second > b.second;
                return a.first < b.first;
            });

        std::vector<std::string> top;
        top.reserve(limit);
        for (size_t i = 0; i < limit; ++i) {
            top.push_back(items[i].first);
        }
        return top;
    }
} // namespace

MitreAggregator::MitreAggregator() {
    matrix_["T1110"] = {"T1110", "Brute Force", "Credential Access", 0};
    matrix_["T1071"] = {"T1071", "C2 Application Protocol", "Command and Control", 0};
    matrix_["T0855"] = {"T0855", "Unauthorized Command Message", "ICS/SCADA Physical", 0};
    matrix_["T1046"] = {"T1046", "Network Service Discovery", "Discovery", 0};
    matrix_["T1190"] = {"T1190", "Exploit Public-Facing Application", "Initial Access", 0};
}

void MitreAggregator::record_attack(::sentinel::nexus::ThreatType type, const std::string& attacker_ip) {
    std::lock_guard<std::mutex> lock(mutex_);

    std::string key;
    uint16_t hint_port = 0;
    uint8_t sev = 2;
    switch (type) {
        case ::sentinel::nexus::THREAT_BRUTE_FORCE:     key = "T1110"; hint_port = 22;  sev = 2; break;
        case ::sentinel::nexus::THREAT_C2_BEACON:       key = "T1071"; hint_port = 443; sev = 1; break;
        case ::sentinel::nexus::THREAT_SCADA_ANOMALY:   key = "T0855"; hint_port = 502; sev = 1; break;
        case ::sentinel::nexus::THREAT_PORT_SWEEP:      key = "T1046"; hint_port = 0;   sev = 3; break;
        case ::sentinel::nexus::THREAT_EXPLOIT_PAYLOAD: key = "T1190"; hint_port = 80;  sev = 1; break;
        default: return;
    }

    auto& stat = matrix_[key];
    stat.occurrences++;

    const std::string zone = key;
    auto& inc = incidents_[zone];
    if (inc.incident_id.empty()) {
        inc.incident_id = format_incident_id(next_incident_seq_++);
        inc.zone = zone;
        inc.tactic = stat.tactic;
    }
    inc.raw_alert_count++;
    inc.min_severity = std::min(inc.min_severity, sev);
    if (sev == 1 || is_critical_ics_port(hint_port)) {
        inc.critical_ot_preserved = true;
    }
    if (!attacker_ip.empty()) {
        inc.src_hosts.insert(attacker_ip);
    }
    if (hint_port != 0) {
        inc.dst_ports.insert(hint_port);
    }
    inc.signature_counts[stat.name]++;
    total_raw_alerts_++;
}

void MitreAggregator::record_correlated_alert(
    const std::string& zone,
    const std::string& tactic,
    const std::string& src_ip,
    const std::string& dst_ip,
    uint16_t dst_port,
    const std::string& signature,
    uint8_t severity)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string cluster_key = zone.empty() ? "UNKNOWN" : zone;
    auto& inc = incidents_[cluster_key];
    if (inc.incident_id.empty()) {
        inc.incident_id = format_incident_id(next_incident_seq_++);
        inc.zone = cluster_key;
        inc.tactic = tactic.empty() ? "Unknown" : tactic;
    }

    inc.raw_alert_count++;
    inc.min_severity = std::min(inc.min_severity, severity);
    if (severity == 1 || is_critical_ics_port(dst_port)) {
        inc.critical_ot_preserved = true;
    }
    if (!src_ip.empty()) inc.src_hosts.insert(src_ip);
    if (!dst_ip.empty()) inc.dst_hosts.insert(dst_ip);
    if (dst_port != 0) inc.dst_ports.insert(dst_port);
    inc.signature_counts[signature.empty() ? "UNKNOWN" : signature]++;
    total_raw_alerts_++;
}

uint64_t MitreAggregator::total_raw_alerts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_raw_alerts_;
}

size_t MitreAggregator::incident_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return incidents_.size();
}

double MitreAggregator::compression_ratio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (incidents_.empty() || total_raw_alerts_ == 0) return 1.0;
    return static_cast<double>(total_raw_alerts_) / static_cast<double>(incidents_.size());
}

std::vector<CorrelatedIncidentSummary> MitreAggregator::snapshot_incidents() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CorrelatedIncidentSummary> out;
    out.reserve(incidents_.size());
    for (const auto& [_, inc] : incidents_) {
        CorrelatedIncidentSummary sum;
        sum.incident_id = inc.incident_id;
        sum.zone = inc.zone;
        sum.tactic = inc.tactic;
        sum.raw_alerts_compressed = inc.raw_alert_count;
        sum.unique_src_hosts = inc.src_hosts.size();
        sum.unique_dst_hosts = inc.dst_hosts.size();
        sum.sig_shannon_entropy = compute_shannon_entropy(inc.signature_counts, inc.raw_alert_count);
        sum.critical_ot_preserved = inc.critical_ot_preserved;
        sum.top_signatures = compute_top_k_signatures(inc.signature_counts, 3);
        out.push_back(std::move(sum));
    }
    return out;
}

std::string MitreAggregator::generate_matrix_json() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream ss;
    ss << "[\n";
    size_t i = 0;
    for (const auto& [_, stat] : matrix_) {
        ss << "  {\n"
           << "    \"technique_id\": \"" << json_escape(stat.technique_id) << "\",\n"
           << "    \"name\": \"" << json_escape(stat.name) << "\",\n"
           << "    \"tactic\": \"" << json_escape(stat.tactic) << "\",\n"
           << "    \"count\": " << stat.occurrences << "\n"
           << "  }" << (++i < matrix_.size() ? ",\n" : "\n");
    }
    ss << "]";
    return ss.str();
}

std::string MitreAggregator::generate_incidents_json() const {
    const auto summaries = snapshot_incidents();
    std::ostringstream ss;
    ss << "[\n";
    for (size_t i = 0; i < summaries.size(); ++i) {
        const auto& s = summaries[i];
        ss << "  {\n"
           << "    \"incident_id\": \"" << json_escape(s.incident_id) << "\",\n"
           << "    \"zone\": \"" << json_escape(s.zone) << "\",\n"
           << "    \"tactic\": \"" << json_escape(s.tactic) << "\",\n"
           << "    \"raw_alerts_compressed\": " << s.raw_alerts_compressed << ",\n"
           << "    \"unique_src_hosts\": " << s.unique_src_hosts << ",\n"
           << "    \"unique_dst_hosts\": " << s.unique_dst_hosts << ",\n"
           << "    \"sig_shannon_entropy\": " << std::fixed << std::setprecision(3) << s.sig_shannon_entropy << ",\n"
           << "    \"critical_ot_preserved\": " << (s.critical_ot_preserved ? "true" : "false") << ",\n"
           << "    \"top_signatures\": [";
        for (size_t j = 0; j < s.top_signatures.size(); ++j) {
            ss << "\"" << json_escape(s.top_signatures[j]) << "\"" << (j + 1 < s.top_signatures.size() ? ", " : "");
        }
        ss << "]\n"
           << "  }" << (i + 1 < summaries.size() ? ",\n" : "\n");
    }
    ss << "]";
    return ss.str();
}

void MitreAggregator::reset_incidents() {
    std::lock_guard<std::mutex> lock(mutex_);
    incidents_.clear();
    total_raw_alerts_ = 0;
    next_incident_seq_ = 1;
}

} // namespace sentinel::nexus::intelligence