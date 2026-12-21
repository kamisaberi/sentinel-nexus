#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

#include "core/HybridPqcMesh.hpp"

#define REQUIRE(cond)                                                              \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " #cond << std::endl;   \
            return 1;                                                              \
        }                                                                          \
    } while (0)

int main() {
    using sentinel::nexus::core::HybridKemKeypair;
    using sentinel::nexus::core::HybridPqcMesh;
    using sentinel::nexus::core::HybridSigKeypair;

    std::cout << "========================================================\n"
              << "  SENTINEL-NEXUS PILLAR P04 HYBRID PQC VERIFICATION\n"
              << "========================================================\n";

    REQUIRE(HybridPqcMesh::is_pqc_runtime_available() == true);

    // 1. Live Hybrid KEM: X25519 + ML-KEM-1024 (NIST FIPS 203)
    HybridKemKeypair bob_kem{};
    REQUIRE(HybridPqcMesh::generate_kem_keypair(bob_kem) == true);

    const auto t0 = std::chrono::steady_clock::now();
    const auto enc = HybridPqcMesh::encapsulate(bob_kem.public_bundle);
    const auto t1 = std::chrono::steady_clock::now();
    REQUIRE(enc.ok == true);
    REQUIRE(enc.mlkem1024_ciphertext.size() == 1568); // FIPS 203 ML-KEM-1024 ciphertext size

    std::array<uint8_t, 32> bob_secret{};
    const bool dec_ok = HybridPqcMesh::decapsulate(
        bob_kem, enc.eph_x25519_spki_der, enc.mlkem1024_ciphertext, bob_secret);
    REQUIRE(dec_ok == true);
    REQUIRE(bob_secret == enc.shared_secret);

    const double enc_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    std::cout << "[PASS] X25519 + ML-KEM-1024: exact 32B secret match (ct="
              << enc.mlkem1024_ciphertext.size() << " B, encap=" << enc_us << " us).\n";

    // 1-bit tamper on ML-KEM-1024 ciphertext triggers implicit rejection (secret mismatch)
    auto tampered_ct = enc.mlkem1024_ciphertext;
    tampered_ct[tampered_ct.size() / 2] ^= 0x01U;
    std::array<uint8_t, 32> bob_bad_secret{};
    const bool bad_dec = HybridPqcMesh::decapsulate(
        bob_kem, enc.eph_x25519_spki_der, tampered_ct, bob_bad_secret);
    REQUIRE(!bad_dec || bob_bad_secret != enc.shared_secret);
    std::cout << "[PASS] X25519 + ML-KEM-1024: 1-bit ciphertext tamper rejected.\n";

    // 2. Live Hybrid Signatures: ED25519 + ML-DSA-65 (NIST FIPS 204)
    HybridSigKeypair node_sig{};
    REQUIRE(HybridPqcMesh::generate_sig_keypair(node_sig) == true);

    const std::string payload = "SENTINEL-NEXUS::ATTEST::NODE-01::CBF_CERT_VERIFIED";
    const std::span<const uint8_t> msg(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());

    const auto sig = HybridPqcMesh::sign_hybrid(node_sig, msg);
    REQUIRE(sig.ok == true);
    REQUIRE(sig.sig_ed25519.size() == 64);
    REQUIRE(sig.sig_mldsa65.size() == 3309); // FIPS 204 ML-DSA-65 signature size
    REQUIRE(HybridPqcMesh::verify_hybrid(node_sig.public_bundle, msg, sig) == true);

    // 1-bit tamper on message -> rejected
    std::string bad_payload = payload;
    bad_payload[bad_payload.size() - 1] ^= 0x01;
    const std::span<const uint8_t> bad_msg(
        reinterpret_cast<const uint8_t*>(bad_payload.data()), bad_payload.size());
    REQUIRE(HybridPqcMesh::verify_hybrid(node_sig.public_bundle, bad_msg, sig) == false);

    // 1-bit tamper on classical ED25519 component -> rejected
    auto bad_ed_sig = sig;
    bad_ed_sig.sig_ed25519[0] ^= 0x01U;
    REQUIRE(HybridPqcMesh::verify_hybrid(node_sig.public_bundle, msg, bad_ed_sig) == false);

    // 1-bit tamper on post-quantum ML-DSA-65 component -> rejected
    auto bad_pqc_sig = sig;
    bad_pqc_sig.sig_mldsa65[0] ^= 0x01U;
    REQUIRE(HybridPqcMesh::verify_hybrid(node_sig.public_bundle, msg, bad_pqc_sig) == false);

    std::cout << "[PASS] ED25519 + ML-DSA-65: dual sign/verify & 1-bit tamper rejection (ed="
              << sig.sig_ed25519.size() << " B, mldsa65=" << sig.sig_mldsa65.size() << " B).\n";
    return 0;
}