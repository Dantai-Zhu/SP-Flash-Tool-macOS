#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

std::vector<unsigned char> spft_extract_preloader_emi(
    const std::vector<unsigned char> &input);

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

int main()
{
    int failures = 0;

    // MTK_BIN: the payload begins 0xC bytes after the magic.
    std::vector<unsigned char> a(4, 0);
    const unsigned char binmagic[8] = {'M','T','K','_','B','I','N', 0};
    a.insert(a.end(), binmagic, binmagic + 7);
    for (int i = 0; i < 8; ++i) a.push_back((unsigned char)i);
    const unsigned char payload[] = {0x11, 0x22, 0x33, 0x44, 0x55};
    a.insert(a.end(), payload, payload + sizeof(payload));
    std::vector<unsigned char> expected_bin(a.begin() + 4 + 12, a.end());
    auto ea = spft_extract_preloader_emi(a);
    if (ea != expected_bin)
        ++failures;
    std::printf("emi_mtk_bin size=%zu\n", ea.size());

    // BLOADER header at the start: the full image is accepted.
    std::vector<unsigned char> b = {'M','T','K','_','B','L','O','A','D','E','R',
                                    '_','I','N','F','O','_','v','9','9'};
    auto eb = spft_extract_preloader_emi(b);
    if (eb != b) ++failures;
    std::printf("emi_bloader size=%zu\n", eb.size());

    // "MMM\\x01\\x38..." wrapper with a 0x20-byte EMI and a 0x80-byte signature.
    std::vector<unsigned char> w(0x200, 0);
    const unsigned char wrap[8] = {0x4D,0x4D,0x4D,0x01,0x38,0x00,0x00,0x00};
    std::memcpy(w.data(), wrap, 8);
    put32(w.data() + 0x20, 0x180);
    put32(w.data() + 0x2C, 0x80);
    for (size_t i = 0; i < 0x100; ++i) w[0x30 + i] = (unsigned char)i;
    put32(w.data() + 0xFC, 0x20);
    std::vector<unsigned char> expected(w.begin() + 0xDC,
                                        w.begin() + 0xFC);
    auto ew = spft_extract_preloader_emi(w);
    if (ew != expected) ++failures;
    std::printf("emi_wrapper size=%zu\n", ew.size());

    std::printf("RESULT=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures ? 1 : 0;
}
