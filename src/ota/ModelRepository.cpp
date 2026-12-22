#include "ModelRepository.hpp"
#include "core/Logger.hpp"
#include <fstream>
#include <iomanip>
#include <openssl/evp.h>
#include <sstream>

namespace sentinel::nexus::ota {

namespace {
    std::string escape_json_str(const std::string& input) {
        std::string out;
        out.reserve(input.size() + 4);
        for (unsigned char c : input) {
            switch (c) {
                case '\"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c >= 0x20) out.push_back(static_cast<char>(c));
                    break;
            }
        }
        return out;
    }
} // namespace

void ModelRepository::initialize(const std::string& repository_dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    repo_dir_ = repository_dir;

    std::error_code ec;
    std::filesystem::create_directories(repo_dir_, ec);

    std::filesystem::path sample_v1 = repo_dir_ / "network_threat_v1.onnx";
    if (!std::filesystem::exists(sample_v1, ec)) {
        std::ofstream dummy(sample_v1, std::ios::binary);
        dummy << "ONNX_SENTINEL_WEIGHTS_V1_STABLE";
        dummy.close();
    }

    scan_repository();
    NEXUS_LOG_INFO("ModelRepository initialized at: " + repo_dir_.string());
}

std::string ModelRepository::calculate_file_sha256(const std::filesystem::path& file_path) const {
    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) return "";

    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return "";

    bool ok = (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    char buffer[32768];
    while (ok && file.read(buffer, sizeof(buffer))) {
        ok = (EVP_DigestUpdate(ctx, buffer, static_cast<size_t>(file.gcount())) == 1);
    }
    if (ok && file.gcount() > 0) {
        ok = (EVP_DigestUpdate(ctx, buffer, static_cast<size_t>(file.gcount())) == 1);
    }

    unsigned char hash[EVP_MAX_MD_SIZE]{};
    unsigned int hash_len = 0;
    if (ok) {
        ok = (EVP_DigestFinal_ex(ctx, hash, &hash_len) == 1);
    }
    EVP_MD_CTX_free(ctx);

    if (!ok) return "";
    std::ostringstream ss;
    for (unsigned int i = 0; i < hash_len; ++i) {
        ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return ss.str();
}

bool ModelRepository::scan_repository() {
    std::vector<StoredModel> found;
    std::error_code ec;
    if (!std::filesystem::exists(repo_dir_, ec)) return false;

    for (const auto& entry : std::filesystem::directory_iterator(repo_dir_, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
            std::string filename = entry.path().filename().string();
            std::string sha = calculate_file_sha256(entry.path());
            uint64_t size = static_cast<uint64_t>(std::filesystem::file_size(entry.path(), ec));
            if (ec) { size = 0; ec.clear(); }

            found.push_back({
                .filename = filename,
                .full_path = entry.path().string(),
                .sha256_hash = sha,
                .file_size_bytes = size,
                .is_valid_onnx = true
            });
        }
    }

    cached_models_ = std::move(found);
    return true;
}

std::vector<StoredModel> ModelRepository::list_models() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cached_models_;
}

bool ModelRepository::get_model(const std::string& filename, StoredModel& out_model) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& m : cached_models_) {
        if (m.filename == filename) {
            out_model = m;
            return true;
        }
    }
    return false;
}

std::string ModelRepository::generate_models_json() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream ss;
    ss << "[\n";
    for (size_t i = 0; i < cached_models_.size(); ++i) {
        const auto& m = cached_models_[i];
        const std::string escaped = escape_json_str(m.filename);
        ss << "  {\n"
           << "    \"filename\": \"" << escaped << "\",\n"
           << "    \"sha256\": \"" << m.sha256_hash << "\",\n"
           << "    \"size_bytes\": " << m.file_size_bytes << ",\n"
           << "    \"download_url\": \"/models/" << escaped << "\"\n"
           << "  }" << (i + 1 < cached_models_.size() ? ",\n" : "\n");
    }
    ss << "]";
    return ss.str();
}

} // namespace sentinel::nexus::ota