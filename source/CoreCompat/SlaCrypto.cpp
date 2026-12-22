// RSA implementation of the macOS replacement for SLA_Challenge.dll.
//
// The key layout, PKCS#1 v1.5 / OAEP choices and the byte-pair swaps were
// recovered from the Windows 5.2404 DLL with REA/Ghidra.  The DLL uses two
// fixed keys: the classic SLA challenge (used by BROM) and the OAEP key used
// by DA_SLA_Challenge.

#include "CoreCompat/SlaCrypto.h"

// flashtool_api.h provides the LIBEXPORT / __stdcall macros expected by the
// legacy SLA_Challenge.h header.
#include "BootRom/flashtool_api.h"
#include "BootRom/SLA_Challenge.h"

#include "sla_constants.inc"

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

void swap_adjacent_bytes(unsigned char *data, size_t length)
{
    for (size_t i = 0; i + 1 < length; i += 2)
        std::swap(data[i], data[i + 1]);
}

RSA *make_fixed_rsa(const char *modulus_hex, const char *private_hex)
{
    BIGNUM *n = nullptr;
    BIGNUM *d = nullptr;
    BIGNUM *e = nullptr;
    if (BN_hex2bn(&n, modulus_hex) == 0 || BN_hex2bn(&d, private_hex) == 0) {
        BN_free(n);
        BN_free(d);
        return nullptr;
    }
    e = BN_new();
    RSA *rsa = RSA_new();
    if (!e || !rsa || BN_set_word(e, 65537) != 1) {
        BN_free(e);
        BN_free(n);
        BN_free(d);
        RSA_free(rsa);
        return nullptr;
    }
    if (RSA_set0_key(rsa, n, e, d) != 1) {
        BN_free(n);
        BN_free(e);
        BN_free(d);
        RSA_free(rsa);
        return nullptr;
    }
    return rsa;
}

int sign_challenge(bool da_mode, const unsigned char *challenge_in,
                   unsigned int challenge_len, unsigned char **out,
                   unsigned int *out_len)
{
    if (!challenge_in || !out || !out_len || challenge_len < 16)
        return -1;
    *out = nullptr;
    *out_len = 0;

    RSA *rsa = da_mode
        ? make_fixed_rsa(kSlaDaModulusHex, kSlaDaPrivateHex)
        : make_fixed_rsa(kSlaBromModulusHex, kSlaBromPrivateHex);
    if (!rsa)
        return -1;

    const int size = RSA_size(rsa);
    unsigned char *encrypted = static_cast<unsigned char *>(std::malloc(size));
    if (!encrypted) {
        RSA_free(rsa);
        return -1;
    }

    int ok = 0;
    if (da_mode) {
        std::vector<unsigned char> padded(static_cast<size_t>(size));
        if (RSA_padding_add_PKCS1_OAEP_mgf1(padded.data(), size,
                                            challenge_in, 16,
                                            nullptr, 0,
                                            EVP_sha256(), nullptr) == 1) {
            int n = RSA_private_encrypt(size, padded.data(), encrypted, rsa,
                                        RSA_NO_PADDING);
            if (n > 0) {
                *out = encrypted;
                *out_len = static_cast<unsigned int>(n);
                ok = 1;
            }
        }
    } else {
        // The BROM variant mirrors the DLL: challenge bytes are pair-swapped
        // before the fixed 16-byte PKCS#1 v1.5 private operation, and the
        // resulting block is swapped once more.
        std::vector<unsigned char> input(static_cast<size_t>(size), 0);
        const size_t copied = std::min<size_t>(challenge_len, input.size());
        std::memcpy(input.data(), challenge_in, copied);
        swap_adjacent_bytes(input.data(), copied);
        int n = RSA_private_encrypt(16, input.data(), encrypted, rsa,
                                    RSA_PKCS1_PADDING);
        if (n > 0) {
            swap_adjacent_bytes(encrypted, static_cast<size_t>(n));
            *out = encrypted;
            *out_len = static_cast<unsigned int>(n);
            ok = 1;
        }
    }

    RSA_free(rsa);
    if (!ok) {
        std::free(encrypted);
        return -1;
    }
    return 0;
}

} // namespace

extern "C" int SLA_Challenge(void *usr_arg, const unsigned char *p_challenge_in,
                             unsigned int challenge_in_len,
                             unsigned char **pp_challenge_out,
                             unsigned int *p_challenge_out_len)
{
    (void)usr_arg;
    return sign_challenge(false, p_challenge_in, challenge_in_len,
                          pp_challenge_out, p_challenge_out_len);
}

extern "C" int SLA_Challenge_END(void *usr_arg, unsigned char *p_challenge_out)
{
    (void)usr_arg;
    std::free(p_challenge_out);
    return 0;
}

extern "C" int DA_SLA_Challenge(void *usr_arg,
                                const unsigned char *p_challenge_in,
                                unsigned int challenge_in_len,
                                unsigned char **pp_challenge_out,
                                unsigned int *p_challenge_out_len)
{
    (void)usr_arg;
    return sign_challenge(true, p_challenge_in, challenge_in_len,
                          pp_challenge_out, p_challenge_out_len);
}

extern "C" int DA_SLA_Challenge_END(void *usr_arg,
                                    unsigned char *p_challenge_out)
{
    (void)usr_arg;
    std::free(p_challenge_out);
    return 0;
}

extern "C" int SLA_Feature_Config(void)
{
    return 2;
}
