// Prints SLA_Challenge / DA_SLA_Challenge signatures for verification by
// tests/verify_sla.py (which checks them with the public RSA keys).
#include "CoreCompat/SlaCrypto.h"
#include "BootRom/flashtool_api.h"
#include "BootRom/SLA_Challenge.h"

#include <cstdio>

int main()
{
    unsigned char challenge[32];
    for (int i = 0; i < 32; ++i)
        challenge[i] = static_cast<unsigned char>(0x10 + i);
    unsigned char *signature = nullptr;
    unsigned int signature_len = 0;
    if (SLA_Challenge(nullptr, challenge, sizeof(challenge), &signature,
                      &signature_len) != 0 || signature_len != 256)
        return 1;
    std::printf("BROM_LEN=%u\nBROM_HEX=", signature_len);
    for (unsigned int i = 0; i < signature_len; ++i)
        std::printf("%02x", signature[i]);
    std::printf("\n");
    SLA_Challenge_END(nullptr, signature);

    unsigned char da_challenge[16];
    for (int i = 0; i < 16; ++i)
        da_challenge[i] = static_cast<unsigned char>(0xA0 + i);
    signature = nullptr;
    signature_len = 0;
    if (DA_SLA_Challenge(nullptr, da_challenge, sizeof(da_challenge),
                         &signature, &signature_len) != 0 ||
        signature_len != 256)
        return 2;
    std::printf("DA_LEN=%u\nDA_HEX=", signature_len);
    for (unsigned int i = 0; i < signature_len; ++i)
        std::printf("%02x", signature[i]);
    std::printf("\nDA_CHALLENGE_HEX=");
    for (int i = 0; i < 16; ++i)
        std::printf("%02x", da_challenge[i]);
    std::printf("\nBROM_CHALLENGE_HEX=");
    for (int i = 0; i < 32; ++i)
        std::printf("%02x", challenge[i]);
    std::printf("\nFEATURE_CONFIG=%d\n", SLA_Feature_Config());
    DA_SLA_Challenge_END(nullptr, signature);
    return 0;
}
