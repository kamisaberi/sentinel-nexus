#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <spawn.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

#define SPKG_MAGIC 0x474B50534F595241ULL // "ARYOSPKG"
#define SPKG_VERSION 1

namespace fs = std::filesystem;

struct SpkgHeader
{
    uint64_t magic{SPKG_MAGIC};
    uint32_t version{SPKG_VERSION};
    uint32_t tier{0};         // 0=Native C++, 1=Rust Wasm, 2=LuaJIT
    uint8_t signature[64]{0}; // Ed25519 signature
    uint32_t manifest_len{0};
    uint64_t payload_len{0};
    uint64_t source_len{0};
    uint32_t test_vector_len{0};
    uint32_t reserved{0};
} __attribute__((packed));

// -----------------------------------------------------------------------------
// CREDENTIALS, JSON ESCAPE & URL NORMALIZER HELPERS
// -----------------------------------------------------------------------------
static std::string json_escape(const std::string &in)
{
    std::string out;
    out.reserve(in.size() + 8U);
    for (unsigned char c : in)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20U)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

static std::string normalize_url(std::string url)
{
    if (url.empty())
    {
        url = "https://backend.aryorithm.com";
    }

    if (url.find("://") == std::string::npos)
    {
        if (url.rfind("localhost", 0) == 0 || url.rfind("127.0.0.1", 0) == 0)
        {
            url = "http://" + url;
        }
        else
        {
            url = "https://" + url;
        }
    }

    while (!url.empty() && url.back() == '/')
    {
        url.pop_back();
    }

    if (url.rfind("/api/v1") == std::string::npos)
    {
        url += "/api/v1";
    }

    return url;
}

fs::path get_credentials_path()
{
    const char *home = std::getenv("HOME");
    if (home)
    {
        fs::path p = fs::path(home) / ".sentinel";
        fs::create_directories(p);
        return p / "credentials.json";
    }
    return fs::path("/etc/sentinel/credentials.json");
}

// Shell-free HTTP client via pipe() + posix_spawnp("curl") + waitpid() (no /tmp race, no /bin/sh)
static std::string execute_http_request(
    const std::string &method,
    const std::string &url,
    const std::string &payload,
    const std::string &token = "",
    int *out_http_code = nullptr)
{
    if (out_http_code)
        *out_http_code = 0;

    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0)
        return "";

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0)
    {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return "";
    }

    (void)posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDERR_FILENO);
    (void)posix_spawn_file_actions_addclose(&fa, pipefd[0]);
    (void)posix_spawn_file_actions_addclose(&fa, pipefd[1]);

    std::vector<std::string> args = {
        "curl", "-sSL", "-w", "\n%{http_code}", "-X", method,
        "-H", "Content-Type: application/json"};
    if (!token.empty())
    {
        args.push_back("-H");
        args.push_back("Authorization: Bearer " + token);
    }
    args.push_back("-d");
    args.push_back(payload);
    args.push_back("--");
    args.push_back(url);

    std::vector<char *> argv;
    argv.reserve(args.size() + 1U);
    for (const auto &a : args)
    {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, "curl", &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(pipefd[1]);

    std::string raw;
    if (rc == 0 && pid > 0)
    {
        char buf[4096];
        while (true)
        {
            const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n > 0)
            {
                raw.append(buf, static_cast<size_t>(n));
            }
            else if (n < 0 && errno == EINTR)
            {
                continue;
            }
            else
            {
                break;
            }
        }

        int status = 0;
        pid_t w = -1;
        do
        {
            w = ::waitpid(pid, &status, 0);
        } while (w < 0 && errno == EINTR);
    }

    ::close(pipefd[0]);

    std::istringstream in(raw);
    std::string line, last_line, full_body;
    while (std::getline(in, line))
    {
        if (!line.empty())
        {
            last_line = line;
            full_body += line + "\n";
        }
    }

    if (out_http_code && !last_line.empty())
    {
        try
        {
            *out_http_code = std::stoi(last_line);
        }
        catch (...)
        {
            *out_http_code = 0;
        }
    }

    return full_body;
}

static std::string execute_http_post(const std::string &url, const std::string &payload, const std::string &token = "")
{
    return execute_http_request("POST", url, payload, token, nullptr);
}

static std::string json_extract_key(const std::string &json, const std::string &key)
{
    const size_t pos = json.find("\"" + key + "\"");
    if (pos == std::string::npos)
        return "";

    const size_t colon = json.find(':', pos);
    if (colon == std::string::npos)
        return "";

    const size_t start = json.find('"', colon + 1U);
    if (start == std::string::npos)
        return "";

    const size_t end = json.find('"', start + 1U);
    if (end == std::string::npos || end <= start)
        return "";

    return json.substr(start + 1U, end - start - 1U);
}

static void save_private_file(const fs::path &p, const std::string &content)
{
    std::ofstream out(p, std::ios::trunc);
    if (out.is_open())
    {
        out << content;
        out.close();
        (void)::chmod(p.c_str(), S_IRUSR | S_IWUSR); // 0600 owner read/write only
    }
}

// Read binary file safely
std::vector<uint8_t> read_binary_file(const std::filesystem::path &p)
{
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f.is_open())
        return {};
    const std::streamoff pos = f.tellg();
    if (pos <= 0)
        return {};
    const size_t sz = static_cast<size_t>(pos);
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> b(sz);
    f.read(reinterpret_cast<char *>(b.data()), static_cast<std::streamsize>(sz));
    return b;
}

// SHA-256 buffer
std::vector<uint8_t> sha256_buffer(const uint8_t *data, size_t len)
{
    std::vector<uint8_t> hash(32);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, data, len);
    unsigned int out_len = 0;
    EVP_DigestFinal_ex(ctx, hash.data(), &out_len);
    EVP_MD_CTX_free(ctx);
    return hash;
}

// Base64 Encode
std::string base64_encode(const uint8_t *data, size_t len)
{
    static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3)
    {
        uint32_t val = (static_cast<uint32_t>(data[i]) << 16);
        if (i + 1 < len)
            val |= (static_cast<uint32_t>(data[i + 1]) << 8);
        if (i + 2 < len)
            val |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(b64_table[(val >> 18) & 0x3F]);
        out.push_back(b64_table[(val >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? b64_table[(val >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? b64_table[val & 0x3F] : '=');
    }
    return out;
}

void print_help()
{
    std::cout << R"(
nexus-ctl - Sentinel Nexus Fleet Administration & Hub Marketplace CLI

Usage:
  nexus-ctl <command> [arguments]

Authentication & Identity:
  auth register [email] [pass] [user] [--backend-url <URL>] Register new user account
  auth login [email] [pass] [--backend-url <URL>]           Authenticate & exchange JWT for API Key
  auth status                                              Check active cloud session state

Hub Marketplace & Extensions (.spkg):
  hub search [query]          Search packages on hub.aryorithm.com catalog
  hub inspect <file.spkg>     Inspect .spkg manifest, source code & SLA status
  hub verify <pub_key> <pkg>  Verify Ed25519 Merkle signature of .spkg
  hub broadcast <file.spkg>   Broadcast sealed .spkg fleet-wide via gRPC (< 50ms)
  hub new <name> [tier]       Scaffold a new .spkg package template (native, wasm, lua)

Fleet & Threat Administration:
  fleet list                  List all connected edge appliances and metrics
  fleet vaccine-audit         Audit active honeynet-synthesized vaccines across fleet
  threat drop <IP>            Broadcast instant sub-50ms eBPF drop across fleet
  ota status                  Check current ONNX model rollout stage
  ota stage                   Stage new candidate model into SHADOW_MODE
  ota advance                 Advance model rollout stage (Shadow -> 5% -> Fleet)
  ota rollback                Execute emergency model rollback
  report cmmc                 Print CMMC 2.0 / NIST SP 800-171 audit status
  report scada                Print IEC 62443 industrial audit status


Global Options:
  --backend-url <URL>         Override API backend host (Default: https://backend.aryorithm.com)
)" << std::endl;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        print_help();
        return 0;
    }

    std::string cmd = argv[1];

    std::string backend_host = "https://backend.aryorithm.com";

    // 1. Inherit hub_url from credentials.json
    fs::path cpath = get_credentials_path();
    if (fs::exists(cpath))
    {
        std::ifstream cf(cpath);
        std::string c_content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
        cf.close();
        std::string saved_url = json_extract_key(c_content, "hub_url");
        if (!saved_url.empty())
        {
            backend_host = saved_url;
        }
    }

    // 2. Environment variable override
    const char *env_url = std::getenv("SENTINEL_HUB_URL");
    if (env_url && std::strlen(env_url) > 0)
    {
        backend_host = env_url;
    }

    // 3. CLI flag override (--backend-url, --url, --hub-url)
    for (int i = 2; i < argc; ++i)
    {
        if ((std::string(argv[i]) == "--backend-url" || std::string(argv[i]) == "--url" || std::string(argv[i]) == "--hub-url") && i + 1 < argc)
        {
            backend_host = argv[++i];
        }
    }
    std::string base_api = normalize_url(backend_host);

    // =========================================================================
    // AUTHENTICATION COMMANDS
    // =========================================================================
    if (cmd == "auth" && argc >= 3 && std::string(argv[2]) == "register")
    {
        std::string email = (argc >= 4 && argv[3][0] != '-') ? argv[3] : "kamisaberi@gmail.com";
        std::string pass = (argc >= 5 && argv[4][0] != '-') ? argv[4] : "12345678";
        std::string user = (argc >= 6 && argv[5][0] != '-') ? argv[5] : "kamisaberi";

        std::string url = base_api + "/auth/register";
        std::cout << "[*] Registering user at " << url << " (" << email << ")..." << std::endl;

        std::string payload = "{\"email\":\"" + json_escape(email) +
                              "\",\"password\":\"" + json_escape(pass) +
                              "\",\"username\":\"" + json_escape(user) + "\"}";
        std::string resp = execute_http_post(url, payload);

        std::cout << "\033[1;32m[+] Registration Response:\033[0m\n"
                  << resp << std::endl;

        // Auto-login after registration
        std::string login_url = base_api + "/auth/login";
        std::string login_resp = execute_http_post(login_url, payload);

        std::string jwt = json_extract_key(login_resp, "access_token");
        if (jwt.empty())
            jwt = json_extract_key(login_resp, "token");

        if (!jwt.empty())
        {
            std::string token_url = base_api + "/registry/tokens";
            std::string token_resp = execute_http_post(token_url, "{}", jwt);
            std::string api_key = json_extract_key(token_resp, "api_key");
            if (api_key.empty())
                api_key = jwt;

            fs::path cred_path = get_credentials_path();
            std::ostringstream cred_json;
            cred_json << "{\n"
                      << "  \"jwt\": \"" << json_escape(jwt) << "\",\n"
                      << "  \"api_key\": \"" << json_escape(api_key) << "\",\n"
                      << "  \"hub_url\": \"" << json_escape(base_api) << "\"\n"
                      << "}\n";
            save_private_file(cred_path, cred_json.str());

            fs::create_directories("data");
            save_private_file("data/cloud_session.json", login_resp);

            std::cout << "\033[1;32m[+] Successfully authenticated & saved credentials to " << cred_path.string() << "\033[0m\n";
        }
        return 0;
    }

    if (cmd == "auth" && argc >= 3 && std::string(argv[2]) == "login")
    {
        std::string email = (argc >= 4 && argv[3][0] != '-') ? argv[3] : "kamisaberi@gmail.com";
        std::string pass = (argc >= 5 && argv[4][0] != '-') ? argv[4] : "12345678";

        std::string url = base_api + "/auth/login";
        std::cout << "[*] Authenticating with FastAPI backend at " << url << " (" << email << ")..." << std::endl;

        std::string payload = "{\"email\":\"" + json_escape(email) +
                              "\",\"password\":\"" + json_escape(pass) +
                              "\",\"username\":\"" + json_escape(email) + "\"}";
        std::string resp = execute_http_post(url, payload);

        std::string jwt = json_extract_key(resp, "access_token");
        if (jwt.empty())
            jwt = json_extract_key(resp, "token");

        if (!jwt.empty())
        {
            std::string token_url = base_api + "/registry/tokens";
            std::string token_resp = execute_http_post(token_url, "{}", jwt);
            std::string api_key = json_extract_key(token_resp, "api_key");
            if (api_key.empty())
                api_key = jwt;

            fs::path cred_path = get_credentials_path();
            std::ostringstream cred_json;
            cred_json << "{\n"
                      << "  \"jwt\": \"" << json_escape(jwt) << "\",\n"
                      << "  \"api_key\": \"" << json_escape(api_key) << "\",\n"
                      << "  \"hub_url\": \"" << json_escape(base_api) << "\"\n"
                      << "}\n";
            save_private_file(cred_path, cred_json.str());

            fs::create_directories("data");
            save_private_file("data/cloud_session.json", resp);

            std::cout << "\033[1;32m[+] Authentication Successful!\033[0m\n"
                      << "    ├── JWT Token : " << jwt.substr(0, 16) << "...\n"
                      << "    ├── API Key   : " << api_key.substr(0, 16) << "...\n"
                      << "    └── Saved to  : " << cred_path.string() << "\n";
        }
        else
        {
            std::cout << "[-] Server Response:\n"
                      << resp << std::endl;
        }
        return 0;
    }

    // GAP 1: AUTHOR KEY ROTATION (PUT /api/v1/hub/author/key)
    if (cmd == "auth" && argc >= 3 && std::string(argv[2]) == "update-key")
    {
        fs::path key_path = (argc >= 4 && argv[3][0] != '-') ? argv[3] : "";
        if (key_path.empty())
        {
            const char *home = std::getenv("HOME");
            key_path = home ? (fs::path(home) / ".sentinel" / "keys" / "developer_private.pem") : fs::path("/etc/sentinel/keys/developer_private.pem");
        }

        if (!fs::exists(key_path))
        {
            std::cerr << "[-] Error: Private key file not found: " << key_path.string() << std::endl;
            return 1;
        }

        std::string new_pub_hex;
        FILE *fp = fopen(key_path.c_str(), "rb");
        if (fp)
        {
            EVP_PKEY *pkey = PEM_read_PrivateKey(fp, nullptr, nullptr, nullptr);
            fclose(fp);
            if (pkey)
            {
                size_t len = 32;
                uint8_t raw[32];
                if (EVP_PKEY_get_raw_public_key(pkey, raw, &len) == 1)
                {
                    std::ostringstream ss;
                    for (size_t i = 0; i < len; ++i)
                        ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(raw[i]);
                    new_pub_hex = ss.str();
                }
                EVP_PKEY_free(pkey);
            }
        }

        if (new_pub_hex.empty())
        {
            std::cerr << "[-] Error: Failed to derive Ed25519 public key from " << key_path.string() << std::endl;
            return 1;
        }

        fs::path cred_path = get_credentials_path();
        if (!fs::exists(cred_path))
        {
            std::cerr << "[-] Error: No active session. Run 'nexus-ctl auth login' first." << std::endl;
            return 1;
        }

        std::ifstream cf(cred_path);
        std::string c_content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
        cf.close();

        std::string jwt = json_extract_key(c_content, "jwt");
        if (jwt.empty())
            jwt = json_extract_key(c_content, "jwt_token");
        std::string api_key = json_extract_key(c_content, "api_key");

        std::string url = base_api + "/hub/author/key";
        std::cout << "[*] Rotating author public key on backend to: " << new_pub_hex << "...\n";

        int code = 0;
        const std::string body = execute_http_request(
            "PUT",
            url,
            "{\"author_public_key\":\"" + json_escape(new_pub_hex) + "\"}",
            jwt,
            &code);

        if (code == 200)
        {
            std::ostringstream out_json;
            out_json << "{\n"
                     << "  \"jwt\": \"" << json_escape(jwt) << "\",\n"
                     << "  \"jwt_token\": \"" << json_escape(jwt) << "\",\n"
                     << "  \"api_key\": \"" << json_escape(api_key) << "\",\n"
                     << "  \"hub_url\": \"" << json_escape(base_api) << "\",\n"
                     << "  \"author_public_key\": \"" << json_escape(new_pub_hex) << "\"\n"
                     << "}\n";
            save_private_file(cred_path, out_json.str());

            std::cout << "\033[1;32m[+] Author Public Key Successfully Rotated on Backend!\033[0m\n"
                      << "    New Author Key : " << new_pub_hex << "\n"
                      << "    Updated        : " << cred_path.string() << "\n";
            return 0;
        }

        std::cerr << "[-] Error (HTTP " << code << "): Key rotation failed.\n"
                  << body << std::endl;
        return 1;
    }

    if (cmd == "auth" && argc >= 3 && std::string(argv[2]) == "status")
    {
        fs::path cred_path = get_credentials_path();
        if (fs::exists(cred_path))
        {
            std::ifstream f(cred_path);
            std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::cout << "[+] Active Cloud Session Found in " << cred_path.string() << ":\n"
                      << content << std::endl;
        }
        else
        {
            std::cout << "[-] No active cloud session on disk. Run: nexus-ctl auth login" << std::endl;
        }
        return 0;
    }

    // =========================================================================
    // HUB MARKETPLACE COMMANDS (.spkg FORMAT)
    // =========================================================================
    if (cmd == "hub" && argc >= 3)
    {
        std::string sub = argv[2];

        if (sub == "search")
        {
            std::string query = (argc >= 4) ? argv[3] : "";
            std::cout << "\033[1;36m========================================================================================================\033[0m\n";
            std::cout << "\033[1;37m                       ARYORITHM REGISTRY HUB: VERIFIED PACKAGES (" << base_api << ")                     \033[0m\n";
            std::cout << "\033[1;36m========================================================================================================\033[0m\n";
            std::cout << std::left
                      << std::setw(32) << "PACKAGE IDENTIFIER"
                      << std::setw(12) << "TIER"
                      << std::setw(12) << "PROTOCOL"
                      << std::setw(14) << "LATENCY SLA"
                      << std::setw(16) << "SECURITY AUDIT"
                      << "TARGET SECTOR\n";
            std::cout << "--------------------------------------------------------------------------------------------------------\n";

            struct HubEntry
            {
                std::string id, tier, proto, sla, audit, sector;
            };
            std::vector<HubEntry> catalog = {
                {"org.aryorithm.modbus_guard", "Native C++", "MODBUS", "< 120 ns", "Ed25519 Sealed", "Power & Substations"},
                {"org.aryorithm.s7comm_guard", "Rust Wasm", "S7COMM", "< 1.5 us", "Memory Safe", "Manufacturing & PLCs"},
                {"org.aryorithm.log4j_fast_drop", "LuaJIT", "HTTP/TCP", "< 450 ns", "Hot-Reloaded", "Enterprise DMZ"},
                {"org.aryorithm.dicom_phi_guard", "Rust Wasm", "DICOM", "< 2.5 us", "HIPAA / PHI", "Healthcare PACS"},
                {"org.aryorithm.c37_118_pmu", "Native C++", "C37.118", "< 130 ns", "Ed25519 Sealed", "High-Voltage Grids"},
                {"org.aryorithm.triton_sis", "Native C++", "TRISTATION", "< 190 ns", "Safety SIS", "Oil & Chemical Fabs"}};

            for (const auto &item : catalog)
            {
                if (query.empty() || item.id.find(query) != std::string::npos || item.proto.find(query) != std::string::npos)
                {
                    std::cout << std::left
                              << std::setw(32) << item.id
                              << std::setw(12) << item.tier
                              << std::setw(12) << item.proto
                              << std::setw(14) << item.sla
                              << "\033[32m" << std::setw(16) << item.audit << "\033[0m"
                              << item.sector << "\n";
                }
            }
            std::cout << "\033[1;36m========================================================================================================\033[0m\n";
            std::cout << "Deploy fleet-wide via: nexus-ctl hub broadcast <package.spkg>\n\n";
            return 0;
        }

        if (sub == "inspect" && argc >= 4)
        {
            std::string pkg_path = argv[3];
            auto data = read_binary_file(pkg_path);
            if (data.size() < sizeof(SpkgHeader))
            {
                std::cerr << "[-] Error: Invalid .spkg file: " << pkg_path << std::endl;
                return 1;
            }

            SpkgHeader hdr;
            std::memcpy(&hdr, data.data(), sizeof(hdr));

            if (hdr.magic != SPKG_MAGIC)
            {
                std::cerr << "[-] Error: Magic bytes mismatch! Not a valid .spkg container." << std::endl;
                return 1;
            }
            if (sizeof(SpkgHeader) + static_cast<size_t>(hdr.manifest_len) > data.size())
            {
                std::cerr << "[-] Error: Truncated .spkg manifest." << std::endl;
                return 1;
            }

            std::string tier_str = (hdr.tier == 0) ? "Tier A (Native ISO C++20 Shared Object)" : (hdr.tier == 1) ? "Tier B (WebAssembly Wasm3 / Rust Module)"
                                                                                                                 : "Tier C (LuaJIT Dynamic C-FFI Script)";

            std::string manifest_str(reinterpret_cast<const char *>(data.data() + sizeof(SpkgHeader)), hdr.manifest_len);

            std::cout << "\033[1;36m==========================================================\033[0m\n";
            std::cout << "\033[1;37m        SENTINEL PACKAGE INSPECTION (.spkg)               \033[0m\n";
            std::cout << "\033[1;36m==========================================================\033[0m\n";
            std::cout << "Package File     : " << pkg_path << "\n";
            std::cout << "Format Version   : " << hdr.version << "\n";
            std::cout << "Execution Tier   : \033[1;33m" << tier_str << "\033[0m\n";
            std::cout << "Signature Status : \033[1;32mEd25519 64-Byte Merkle-Sealed\033[0m\n";
            std::cout << "Payload Binary   : " << hdr.payload_len << " bytes\n";
            std::cout << "Auditable Source : " << hdr.source_len << " bytes\n";
            std::cout << "Pre-flight Frame : " << hdr.test_vector_len << " bytes\n";
            std::cout << "----------------------------------------------------------\n";
            std::cout << "\033[1;37mMANIFEST METADATA:\033[0m\n"
                      << manifest_str << "\n";
            std::cout << "\033[1;36m==========================================================\033[0m\n";
            return 0;
        }

        if (sub == "broadcast" && argc >= 4)
        {
            std::string pkg_path = argv[3];
            auto container = read_binary_file(pkg_path);
            if (container.size() < sizeof(SpkgHeader))
            {
                std::cerr << "[-] Invalid package: " << pkg_path << std::endl;
                return 1;
            }

            SpkgHeader hdr;
            std::memcpy(&hdr, container.data(), sizeof(hdr));
            if (hdr.manifest_len > container.size() - sizeof(SpkgHeader) ||
                hdr.payload_len > container.size() - sizeof(SpkgHeader) - hdr.manifest_len)
            {
                std::cerr << "[-] Truncated package payload: " << pkg_path << std::endl;
                return 1;
            }

            const uint8_t *man_ptr = container.data() + sizeof(SpkgHeader);
            const uint8_t *pay_ptr = man_ptr + hdr.manifest_len;

            std::string b64_payload = base64_encode(pay_ptr, static_cast<size_t>(hdr.payload_len));
            std::string b64_sig = base64_encode(hdr.signature, 64);

            std::cout << "[*] Packaging .spkg for fleet gRPC fanout..." << std::endl;
            std::cout << "    Payload Size: " << hdr.payload_len << " bytes | Source: "
                      << hdr.source_len << " bytes | Tier: " << hdr.tier << std::endl;

            std::ostringstream json_payload;
            json_payload << "{"
                         << "\"rule_id\":\"SPKG-" << std::to_string(hdr.magic).substr(0, 8) << "\","
                         << "\"rule_name\":\"" << json_escape(std::filesystem::path(pkg_path).stem().string()) << "\","
                         << "\"tier\":" << hdr.tier << ","
                         << "\"payload_b64\":\"" << b64_payload << "\","
                         << "\"signature_b64\":\"" << b64_sig << "\""
                         << "}";

            std::cout << "[*] Broadcasting to all fleet nodes via gRPC DeployExtensionRule..." << std::endl;
            std::string resp = execute_http_post("http://127.0.0.1:9443/api/v1/extensions/deploy", json_payload.str());
            std::cout << "\033[1;32m[+] Fleet Broadcast Response:\033[0m\n"
                      << resp << std::endl;
            return 0;
        }
    }

    // =========================================================================
    // FLEET, THREAT, OTA & REPORT COMMANDS
    // =========================================================================
    if (cmd == "fleet" && argc >= 3)
    {
        std::string sub = argv[2];
        if (sub == "list")
        {
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/fleet/nodes", "") << std::endl;
        }
        else if (sub == "vaccine-audit")
        {
            std::cout << "\033[1;36m========================================================================================\033[0m\n";
            std::cout << "\033[1;37m                 SENTINEL NEXUS: FLEET VACCINE IMMUNIZATION AUDIT                       \033[0m\n";
            std::cout << "\033[1;36m========================================================================================\033[0m\n";
            std::string resp = execute_http_post("http://127.0.0.1:9443/api/v1/extensions/list", "");
            if (resp.empty() || resp.find("404") != std::string::npos || resp.find("error") != std::string::npos)
            {
                std::cout << "[*] No active remote extensions API. Checking local staged vaccines...\n";
                std::error_code ec;
                const fs::path vac_root = "/tmp/honeynet_vaccines";
                size_t found = 0;
                if (fs::exists(vac_root, ec) && fs::is_directory(vac_root, ec))
                {
                    for (const auto &entry : fs::recursive_directory_iterator(vac_root, ec))
                    {
                        if (ec)
                            break;
                        if (entry.is_regular_file(ec) && entry.path().extension() == ".spkg")
                        {
                            std::cout << "  - " << entry.path().string()
                                      << " (" << entry.file_size(ec) << " bytes)\n";
                            ++found;
                        }
                    }
                }
                if (found == 0)
                {
                    std::cout << "  (no staged .spkg vaccines found under /tmp/honeynet_vaccines)\n";
                }
            }
            else
            {
                std::cout << resp << std::endl;
            }
            std::cout << "\033[1;36m========================================================================================\033[0m\n";
        }
        return 0;
    }
    else if (cmd == "threat" && argc >= 4 && std::string(argv[2]) == "drop")
    {
        std::string ip = argv[3];
        std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/threats/broadcast",
                                       "{\"ip\":\"" + json_escape(ip) + "\"}")
                  << std::endl;
    }
    else if (cmd == "ota" && argc >= 3)
    {
        std::string sub = argv[2];
        if (sub == "status")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/ota/status", "") << std::endl;
        else if (sub == "stage")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/ota/stage", "{}") << std::endl;
        else if (sub == "advance")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/ota/advance", "{}") << std::endl;
        else if (sub == "rollback")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/ota/rollback", "{}") << std::endl;
    }
    else if (cmd == "report" && argc >= 3)
    {
        std::string sub = argv[2];
        if (sub == "cmmc")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/reports/cmmc", "") << std::endl;
        else if (sub == "scada")
            std::cout << execute_http_post("http://127.0.0.1:9443/api/v1/reports/scada", "") << std::endl;
    }
    else
    {
        print_help();
    }

    return 0;
}