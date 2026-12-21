#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <span>
#include <string>
#include <vector>

namespace sentinel::nexus::core {

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};
struct EvpPkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* p) const noexcept { EVP_PKEY_CTX_free(p); }
};
struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* p) const noexcept { EVP_MD_CTX_free(p); }
};

using EvpPkeyPtr    = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using EvpMdCtxPtr   = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

struct HybridKemPublicBundle {
    std::vector<uint8_t> x25519_spki_der;
    std::vector<uint8_t> mlkem1024_spki_der;
};

struct HybridKemKeypair {
    EvpPkeyPtr x25519;
    EvpPkeyPtr mlkem1024;
    HybridKemPublicBundle public_bundle;
};

struct HybridKemEncapsulation {
    bool ok{false};
    std::vector<uint8_t> eph_x25519_spki_der;
    std::vector<uint8_t> mlkem1024_ciphertext;
    std::array<uint8_t, 32> shared_secret{};
};

struct HybridSigPublicBundle {
    std::vector<uint8_t> ed25519_spki_der;
    std::vector<uint8_t> mldsa65_spki_der;
};

struct HybridSigKeypair {
    EvpPkeyPtr ed25519;
    EvpPkeyPtr mldsa65;
    HybridSigPublicBundle public_bundle;
};

struct HybridSignature {
    bool ok{false};
    std::vector<uint8_t> sig_ed25519;
    std::vector<uint8_t> sig_mldsa65;
};

// Pillar P04: Native OpenSSL 3.5 Hybrid Post-Quantum Wire Mesh Primitives
// KEM: X25519 + ML-KEM-1024 (NIST FIPS 203)
// SIG: ED25519 + ML-DSA-65  (NIST FIPS 204)
class HybridPqcMesh {
public:
    static bool export_spki_der(const EVP_PKEY* pkey, std::vector<uint8_t>& out_der) {
        out_der.clear();
        if (!pkey) return false;
        const int len = i2d_PUBKEY(const_cast<EVP_PKEY*>(pkey), nullptr);
        if (len <= 0) return false;
        out_der.resize(static_cast<size_t>(len));
        unsigned char* p = out_der.data();
        return i2d_PUBKEY(const_cast<EVP_PKEY*>(pkey), &p) == len;
    }

    static EvpPkeyPtr import_spki_der(std::span<const uint8_t> der) {
        if (der.empty()) return nullptr;
        const unsigned char* p = der.data();
        EVP_PKEY* pk = d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
        return EvpPkeyPtr(pk);
    }

    static EvpPkeyPtr generate_named_key(const char* alg_name) {
        EvpPkeyCtxPtr ctx(EVP_PKEY_CTX_new_from_name(nullptr, alg_name, nullptr));
        if (!ctx) return nullptr;
        if (EVP_PKEY_keygen_init(ctx.get()) <= 0) return nullptr;
        EVP_PKEY* raw = nullptr;
        if (EVP_PKEY_generate(ctx.get(), &raw) <= 0 || !raw) return nullptr;
        return EvpPkeyPtr(raw);
    }

    static bool is_pqc_runtime_available() {
        EvpPkeyCtxPtr k(EVP_PKEY_CTX_new_from_name(nullptr, "ML-KEM-1024", nullptr));
        EvpPkeyCtxPtr s(EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr));
        return (k != nullptr) && (s != nullptr);
    }

    static bool generate_kem_keypair(HybridKemKeypair& out) {
        out = HybridKemKeypair{};
        out.x25519 = generate_named_key("X25519");
        out.mlkem1024 = generate_named_key("ML-KEM-1024");
        if (!out.x25519 || !out.mlkem1024) return false;
        return export_spki_der(out.x25519.get(), out.public_bundle.x25519_spki_der) &&
               export_spki_der(out.mlkem1024.get(), out.public_bundle.mlkem1024_spki_der);
    }

    static bool combine_hybrid_secret(
        std::span<const uint8_t> ss_x25519,
        std::span<const uint8_t> ss_mlkem,
        std::array<uint8_t, 32>& out_secret)
    {
        static constexpr char kDomain[] = "SENTINEL-P04-X25519-MLKEM1024-V1";
        EvpMdCtxPtr md(EVP_MD_CTX_new());
        if (!md) return false;

        const uint32_t lx = static_cast<uint32_t>(ss_x25519.size());
        const uint32_t lm = static_cast<uint32_t>(ss_mlkem.size());
        unsigned int out_len = 0;

        const bool ok =
            (EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) == 1) &&
            (EVP_DigestUpdate(md.get(), kDomain, sizeof(kDomain) - 1) == 1) &&
            (EVP_DigestUpdate(md.get(), &lx, sizeof(lx)) == 1) &&
            (EVP_DigestUpdate(md.get(), ss_x25519.data(), ss_x25519.size()) == 1) &&
            (EVP_DigestUpdate(md.get(), &lm, sizeof(lm)) == 1) &&
            (EVP_DigestUpdate(md.get(), ss_mlkem.data(), ss_mlkem.size()) == 1) &&
            (EVP_DigestFinal_ex(md.get(), out_secret.data(), &out_len) == 1) &&
            (out_len == out_secret.size());
        return ok;
    }

    static HybridKemEncapsulation encapsulate(const HybridKemPublicBundle& peer_pub) {
        HybridKemEncapsulation res{};

        auto peer_x = import_spki_der(peer_pub.x25519_spki_der);
        auto peer_m = import_spki_der(peer_pub.mlkem1024_spki_der);
        auto eph_x  = generate_named_key("X25519");
        if (!peer_x || !peer_m || !eph_x) return res;
        if (!export_spki_der(eph_x.get(), res.eph_x25519_spki_der)) return res;

        // 1. Classical X25519 agreement
        EvpPkeyCtxPtr dctx(EVP_PKEY_CTX_new_from_pkey(nullptr, eph_x.get(), nullptr));
        if (!dctx || EVP_PKEY_derive_init(dctx.get()) <= 0 ||
            EVP_PKEY_derive_set_peer(dctx.get(), peer_x.get()) <= 0) {
            return res;
        }
        size_t ss_x_len = 0;
        if (EVP_PKEY_derive(dctx.get(), nullptr, &ss_x_len) <= 0 || ss_x_len == 0) return res;
        std::vector<uint8_t> ss_x(ss_x_len);
        if (EVP_PKEY_derive(dctx.get(), ss_x.data(), &ss_x_len) <= 0) return res;
        ss_x.resize(ss_x_len);

        // 2. Post-Quantum ML-KEM-1024 encapsulation
        EvpPkeyCtxPtr ectx(EVP_PKEY_CTX_new_from_pkey(nullptr, peer_m.get(), nullptr));
        if (!ectx || EVP_PKEY_encapsulate_init(ectx.get(), nullptr) <= 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            return res;
        }
        size_t ct_len = 0;
        size_t ss_m_len = 0;
        if (EVP_PKEY_encapsulate(ectx.get(), nullptr, &ct_len, nullptr, &ss_m_len) <= 0 ||
            ct_len == 0 || ss_m_len == 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            return res;
        }
        res.mlkem1024_ciphertext.resize(ct_len);
        std::vector<uint8_t> ss_m(ss_m_len);
        if (EVP_PKEY_encapsulate(ectx.get(),
                                 res.mlkem1024_ciphertext.data(), &ct_len,
                                 ss_m.data(), &ss_m_len) <= 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            OPENSSL_cleanse(ss_m.data(), ss_m.size());
            return res;
        }
        res.mlkem1024_ciphertext.resize(ct_len);
        ss_m.resize(ss_m_len);

        res.ok = combine_hybrid_secret(ss_x, ss_m, res.shared_secret);
        OPENSSL_cleanse(ss_x.data(), ss_x.size());
        OPENSSL_cleanse(ss_m.data(), ss_m.size());
        return res;
    }

    static bool decapsulate(
        const HybridKemKeypair& my_keys,
        std::span<const uint8_t> eph_x25519_spki_der,
        std::span<const uint8_t> mlkem1024_ciphertext,
        std::array<uint8_t, 32>& out_secret)
    {
        if (!my_keys.x25519 || !my_keys.mlkem1024) return false;
        auto eph_peer_x = import_spki_der(eph_x25519_spki_der);
        if (!eph_peer_x || mlkem1024_ciphertext.empty()) return false;

        // 1. Classical X25519 agreement
        EvpPkeyCtxPtr dctx(EVP_PKEY_CTX_new_from_pkey(nullptr, my_keys.x25519.get(), nullptr));
        if (!dctx || EVP_PKEY_derive_init(dctx.get()) <= 0 ||
            EVP_PKEY_derive_set_peer(dctx.get(), eph_peer_x.get()) <= 0) {
            return false;
        }
        size_t ss_x_len = 0;
        if (EVP_PKEY_derive(dctx.get(), nullptr, &ss_x_len) <= 0 || ss_x_len == 0) return false;
        std::vector<uint8_t> ss_x(ss_x_len);
        if (EVP_PKEY_derive(dctx.get(), ss_x.data(), &ss_x_len) <= 0) return false;
        ss_x.resize(ss_x_len);

        // 2. Post-Quantum ML-KEM-1024 decapsulation
        EvpPkeyCtxPtr kctx(EVP_PKEY_CTX_new_from_pkey(nullptr, my_keys.mlkem1024.get(), nullptr));
        if (!kctx || EVP_PKEY_decapsulate_init(kctx.get(), nullptr) <= 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            return false;
        }
        size_t ss_m_len = 0;
        if (EVP_PKEY_decapsulate(kctx.get(), nullptr, &ss_m_len,
                                 mlkem1024_ciphertext.data(), mlkem1024_ciphertext.size()) <= 0 ||
            ss_m_len == 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            return false;
        }
        std::vector<uint8_t> ss_m(ss_m_len);
        if (EVP_PKEY_decapsulate(kctx.get(), ss_m.data(), &ss_m_len,
                                 mlkem1024_ciphertext.data(), mlkem1024_ciphertext.size()) <= 0) {
            OPENSSL_cleanse(ss_x.data(), ss_x.size());
            OPENSSL_cleanse(ss_m.data(), ss_m.size());
            return false;
        }
        ss_m.resize(ss_m_len);

        const bool ok = combine_hybrid_secret(ss_x, ss_m, out_secret);
        OPENSSL_cleanse(ss_x.data(), ss_x.size());
        OPENSSL_cleanse(ss_m.data(), ss_m.size());
        return ok;
    }

    static bool generate_sig_keypair(HybridSigKeypair& out) {
        out = HybridSigKeypair{};
        out.ed25519 = generate_named_key("ED25519");
        out.mldsa65 = generate_named_key("ML-DSA-65");
        if (!out.ed25519 || !out.mldsa65) return false;
        return export_spki_der(out.ed25519.get(), out.public_bundle.ed25519_spki_der) &&
               export_spki_der(out.mldsa65.get(), out.public_bundle.mldsa65_spki_der);
    }

    static bool sign_oneshot(const EVP_PKEY* pkey, std::span<const uint8_t> msg, std::vector<uint8_t>& out_sig) {
        out_sig.clear();
        EvpMdCtxPtr md(EVP_MD_CTX_new());
        if (!md || !pkey) return false;
        if (EVP_DigestSignInit(md.get(), nullptr, nullptr, nullptr, const_cast<EVP_PKEY*>(pkey)) <= 0) {
            return false;
        }
        size_t sig_len = 0;
        if (EVP_DigestSign(md.get(), nullptr, &sig_len, msg.data(), msg.size()) <= 0 || sig_len == 0) {
            return false;
        }
        out_sig.resize(sig_len);
        if (EVP_DigestSign(md.get(), out_sig.data(), &sig_len, msg.data(), msg.size()) <= 0) {
            out_sig.clear();
            return false;
        }
        out_sig.resize(sig_len);
        return true;
    }

    static bool verify_oneshot(const EVP_PKEY* pubkey, std::span<const uint8_t> msg, std::span<const uint8_t> sig) {
        EvpMdCtxPtr md(EVP_MD_CTX_new());
        if (!md || !pubkey || sig.empty()) return false;
        if (EVP_DigestVerifyInit(md.get(), nullptr, nullptr, nullptr, const_cast<EVP_PKEY*>(pubkey)) <= 0) {
            return false;
        }
        return EVP_DigestVerify(md.get(), sig.data(), sig.size(), msg.data(), msg.size()) == 1;
    }

    static HybridSignature sign_hybrid(const HybridSigKeypair& my_keys, std::span<const uint8_t> msg) {
        HybridSignature sig{};
        if (!my_keys.ed25519 || !my_keys.mldsa65) return sig;
        sig.ok = sign_oneshot(my_keys.ed25519.get(), msg, sig.sig_ed25519) &&
                 sign_oneshot(my_keys.mldsa65.get(), msg, sig.sig_mldsa65);
        return sig;
    }

    static bool verify_hybrid(
        const HybridSigPublicBundle& pub_bundle,
        std::span<const uint8_t> msg,
        const HybridSignature& sig)
    {
        if (!sig.ok) return false;
        auto pub_ed  = import_spki_der(pub_bundle.ed25519_spki_der);
        auto pub_dsa = import_spki_der(pub_bundle.mldsa65_spki_der);
        if (!pub_ed || !pub_dsa) return false;
        return verify_oneshot(pub_ed.get(), msg, sig.sig_ed25519) &&
               verify_oneshot(pub_dsa.get(), msg, sig.sig_mldsa65);
    }
};

} // namespace sentinel::nexus::core