#include "Host/Mac/BromProtocol.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

struct FakeIo {
    std::vector<unsigned char> rx;
    std::vector<unsigned char> wrote;
    size_t read_pos = 0;
    int zero_writes = 0;
};

static int fake_write(void *ctx, const uint8_t *data, size_t length, size_t *transferred) {
    FakeIo *io = (FakeIo *)ctx;
    if (length == 0) io->zero_writes++;
    else io->wrote.insert(io->wrote.end(), data, data + length);
    *transferred = length;
    return 0;
}

static int fake_read(void *ctx, uint8_t *data, size_t length, size_t *transferred) {
    FakeIo *io = (FakeIo *)ctx;
    if (io->read_pos >= io->rx.size()) { *transferred = 0; return -1; }
    const size_t n = std::min(length, io->rx.size() - io->read_pos);
    std::memcpy(data, &io->rx[io->read_pos], n);
    io->read_pos += n;
    *transferred = n;
    return 0;
}

static void put_le16(std::vector<unsigned char> &v, uint16_t x) {
    v.push_back((unsigned char)x); v.push_back((unsigned char)(x >> 8));
}
static void put_le32(std::vector<unsigned char> &v, uint32_t x) {
    v.push_back((unsigned char)x); v.push_back((unsigned char)(x >> 8));
    v.push_back((unsigned char)(x >> 16)); v.push_back((unsigned char)(x >> 24));
}
static void put_le64(std::vector<unsigned char> &v, uint64_t x) {
    put_le32(v, (uint32_t)x); put_le32(v, (uint32_t)(x >> 32));
}
static void put_be16(std::vector<unsigned char> &v, uint16_t x) {
    v.push_back((unsigned char)(x >> 8)); v.push_back((unsigned char)x);
}
static void put_be32(std::vector<unsigned char> &v, uint32_t x) {
    v.push_back((unsigned char)(x >> 24)); v.push_back((unsigned char)(x >> 16));
    v.push_back((unsigned char)(x >> 8)); v.push_back((unsigned char)x);
}
static void append(std::vector<unsigned char> &v, const std::vector<unsigned char> &x) {
    v.insert(v.end(), x.begin(), x.end());
}
static spft::BromIo make_io(FakeIo &fake) {
    spft::BromIo io; io.context = &fake; io.write = fake_write; io.read = fake_read; return io;
}

static int g_post_init_calls = 0;
static void *g_post_init_arg = nullptr;
static int g_post_progress_count = 0;
static unsigned char g_post_progress[8] = {};
static void *g_post_progress_arg = nullptr;

static int post_init_cb(void *arg) {
    ++g_post_init_calls;
    g_post_init_arg = arg;
    return 0;
}

static int post_progress_cb(unsigned char percentage, void *arg) {
    g_post_progress_arg = arg;
    if (g_post_progress_count < 8)
        g_post_progress[g_post_progress_count] = percentage;
    ++g_post_progress_count;
    return 0;
}

int main() {
    int failures = 0;

    // GET_HW_CODE (0xFD): echo + 4-byte big-endian word.
    {
        FakeIo f; f.rx = {0xFD, 0x67, 0x68, 0xCA, 0x00};
        uint16_t hw = 0, ver = 0; spft::BromIo io = make_io(f);
        int rc = spft::BromGetHwCode(&io, &hw, &ver);
        printf("hw_code rc=%d hw=0x%04x ver=0x%04x\n", rc, hw, ver);
        if (rc != 0 || hw != 0x6768 || ver != 0xCA00) failures++;
    }
    // GET_HW_SW_VER (0xFC): echo + 8-byte four-word response.
    {
        FakeIo f; f.rx = {0xFC, 0x8A, 0x00, 0xCA, 0x00, 0x00, 0x00, 0x00, 0x00};
        uint16_t sub = 0, ver = 0, sw = 0; spft::BromIo io = make_io(f);
        int rc = spft::BromGetHwSwVer(&io, &sub, &ver, &sw);
        printf("hw_sw rc=%d sub=0x%04x ver=0x%04x sw=0x%04x\n", rc, sub, ver, sw);
        if (rc != 0 || sub != 0x8A00 || ver != 0xCA00 || sw != 0) failures++;
    }
    // BROM READ32 (0xD1): EFUSE register read path.  Command, address and
    // dword count are echoed; returned 32-bit values are big-endian.
    {
        FakeIo f; f.rx.push_back(0xD1);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 2); put_be16(f.rx, 0);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 0x11223344u);
        put_be16(f.rx, 0);
        spft::BromIo io = make_io(f);
        uint32_t words[2] = {};
        int rc = spft::BromRead32Words(&io, 0x70024020u, words, 2);
        printf("read32 rc=%d w0=0x%08x w1=0x%08x wrote=%zu\n", rc,
               words[0], words[1], f.wrote.size());
        if (rc != 0 || words[0] != 0x70024020u || words[1] != 0x11223344u ||
            f.wrote.size() != 9 || f.read_pos != f.rx.size()) failures++;
    }
    {
        FakeIo f; f.rx.push_back(0xD1);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 1);
        put_be16(f.rx, 0x1000);
        spft::BromIo io = make_io(f);
        uint32_t word = 0xDEADBEEFu;
        int rc = spft::BromRead32Words(&io, 0x70024020u, &word, 1);
        printf("read32_status_error rc=0x%x word=0x%08x\n", rc, word);
        if (rc != 0x1000 || word != 0xDEADBEEFu) failures++;
    }
    {
        FakeIo f; f.rx.push_back(0xD1);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 1); put_be16(f.rx, 0);
        put_be32(f.rx, 0xA1B2C3D4u); put_be16(f.rx, 0x1000);
        spft::BromIo io = make_io(f);
        uint32_t word = 0;
        int rc = spft::BromRead32Words(&io, 0x70024020u, &word, 1);
        printf("read32_final_status rc=0x%x word=0x%08x\n", rc, word);
        if (rc != 0x1000 || word != 0xA1B2C3D4u) failures++;
    }
    {
        FakeIo f; spft::BromIo io = make_io(f);
        uint32_t word = 0;
        int rc = spft::BromRead32Words(&io, 0x70024020u, &word, 0);
        printf("read32_zero_count rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 0) failures++;
    }

    // BROM WRITE32 (0xD4): command/address/count echoed; status; each data
    // word echoed; two final status words.
    {
        const uint32_t words[2] = {0x11223344u, 0xA1B2C3D4u};
        FakeIo f; f.rx.push_back(0xD4);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 2);
        put_be16(f.rx, 0);
        put_be32(f.rx, words[0]); put_be32(f.rx, words[1]);
        put_be16(f.rx, 0); put_be16(f.rx, 0);
        spft::BromIo io = make_io(f);
        int rc = spft::BromWrite32Words(&io, 0x70024020u, words, 2);
        printf("write32 rc=%d wrote=%zu read=%zu\n", rc, f.wrote.size(),
               f.read_pos);
        if (rc != 0 || f.wrote.size() != 17 ||
            f.read_pos != f.rx.size()) failures++;
        unsigned char expected[17] = {0xD4};
        const uint32_t values[4] = {0x70024020u, 2, 0x11223344u, 0xA1B2C3D4u};
        for (int i = 0; i < 4; ++i) {
            expected[1 + i * 4] = (unsigned char)(values[i] >> 24);
            expected[2 + i * 4] = (unsigned char)(values[i] >> 16);
            expected[3 + i * 4] = (unsigned char)(values[i] >> 8);
            expected[4 + i * 4] = (unsigned char)values[i];
        }
        if (f.wrote.size() == sizeof(expected) &&
            std::memcmp(f.wrote.data(), expected, sizeof(expected)) != 0)
            failures++;
    }
    {
        const uint32_t word = 0xCAFEBABEu;
        FakeIo f; f.rx.push_back(0xD4);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 1);
        put_be16(f.rx, 0x1000);
        spft::BromIo io = make_io(f);
        int rc = spft::BromWrite32Words(&io, 0x70024020u, &word, 1);
        printf("write32_status_error rc=0x%x wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0x1000 || f.wrote.size() != 9) failures++;
    }
    {
        const uint32_t word = 0xCAFEBABEu;
        FakeIo f; f.rx.push_back(0xD4);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 1);
        put_be16(f.rx, 0); put_be32(f.rx, word); put_be16(f.rx, 0x1000);
        spft::BromIo io = make_io(f);
        int rc = spft::BromWrite32Words(&io, 0x70024020u, &word, 1);
        printf("write32_ack_error rc=0x%x\n", rc);
        if (rc != 0x1000) failures++;
    }
    {
        const uint32_t word = 0xCAFEBABEu;
        FakeIo f; f.rx.push_back(0xD4);
        put_be32(f.rx, 0x70024020u); put_be32(f.rx, 1);
        put_be16(f.rx, 0); put_be32(f.rx, word); put_be16(f.rx, 0);
        put_be16(f.rx, 0x1000);
        spft::BromIo io = make_io(f);
        int rc = spft::BromWrite32Words(&io, 0x70024020u, &word, 1);
        printf("write32_final_status rc=0x%x\n", rc);
        if (rc != 0x1000) failures++;
    }

    const unsigned char small[] = {1,0,2,0,3,0,4,0,0xAA,0xBB,0xCC,0xDD};
    const uint16_t cs = spft::DaChecksum(small, sizeof(small));
    printf("checksum=0x%04x\n", cs);
    if (cs != 0x6662) failures++;

    // SEND_DA (0xD7): echo command/address/length/sig length, status 0,
    // data write, ZLP, then checksum + status.
    {
        FakeIo f;
        f.rx.push_back(0xD7);
        put_be32(f.rx, 0x200000); put_be32(f.rx, sizeof(small)); put_be32(f.rx, 4);
        put_be16(f.rx, 0);          // SEND_DA accepted
        put_be16(f.rx, cs); put_be16(f.rx, 0); // upload result
        spft::BromIo io = make_io(f);
        int rc = spft::BromSendDa(&io, 0x200000, small, sizeof(small), 4, 0x6768);
        printf("send_da_small rc=%d wrote=%zu zeros=%d\n", rc, f.wrote.size(), f.zero_writes);
        if (rc != 0 || f.wrote.size() != sizeof(small) + 13 || f.zero_writes != 1) failures++;
    }

    // A payload crossing the 0x2000 boundary must produce 2 ZLPs (boundary + final).
    std::vector<unsigned char> big(0x2002, 0x5A);
    const uint16_t bigcs = spft::DaChecksum(big.data(), big.size());
    {
        FakeIo f; f.rx.push_back(0xD7);
        put_be32(f.rx, 0x200000); put_be32(f.rx, (uint32_t)big.size()); put_be32(f.rx, 4);
        put_be16(f.rx, 0); put_be16(f.rx, bigcs); put_be16(f.rx, 0);
        spft::BromIo io = make_io(f);
        int rc = spft::BromSendDa(&io, 0x200000, big.data(), big.size(), 4, 0x6768);
        printf("send_da_big rc=%d zeros=%d\n", rc, f.zero_writes);
        if (rc != 0 || f.zero_writes != 2) failures++;
    }
    // 0x2531 has no final ZLP, and no boundary ZLP for a small image.
    {
        FakeIo f; f.rx.push_back(0xD7);
        put_be32(f.rx, 0x200000); put_be32(f.rx, sizeof(small)); put_be32(f.rx, 4);
        put_be16(f.rx, 0); put_be16(f.rx, cs); put_be16(f.rx, 0);
        spft::BromIo io = make_io(f);
        int rc = spft::BromSendDa(&io, 0x200000, small, sizeof(small), 4, 0x2531);
        printf("send_da_2531 rc=%d zeros=%d\n", rc, f.zero_writes);
        if (rc != 0 || f.zero_writes != 0) failures++;
    }
    // SEND_DA may answer 0x1D0D (SLA required).  Verify the 0xE3 challenge
    // handshake bytes and that the DA upload continues after authentication.
    {
        static int sla_calls = 0;
        static int sla_ends = 0;
        static unsigned char fake_response[2] = {0xAA, 0xBB};
        auto fake_sla = [](void *, const unsigned char *, unsigned int len,
                           unsigned char **response, unsigned int *response_len) -> int {
            sla_calls++;
            *response = fake_response;
            *response_len = sizeof(fake_response);
            return len == 16 ? 0 : -1;
        };
        auto fake_sla_end = [](void *, unsigned char *) -> int {
            sla_ends++;
            return 0;
        };
        FakeIo f;
        f.rx.push_back(0xD7);
        put_be32(f.rx, 0x200000); put_be32(f.rx, sizeof(small)); put_be32(f.rx, 4);
        put_be16(f.rx, 0x1D0D);    // SLA required (status words are big-endian)
        f.rx.push_back(0xE3);      // SLA command echo
        put_le32(f.rx, 0);         // request status (not 0x7017)
        put_le32(f.rx, 16);        // challenge length
        for (int i = 0; i < 16; ++i) f.rx.push_back((unsigned char)(0x10 + i));
        put_le32(f.rx, 2);         // device echoes response length
        put_le32(f.rx, 0);         // device accepts response length
        put_le32(f.rx, 0);         // response accepted (< 0xFF)
        put_le16(f.rx, cs); put_le16(f.rx, 0); // normal DA upload result
        spft::BromIo io = make_io(f);
        int rc = spft::BromSendDa(&io, 0x200000, small, sizeof(small), 4,
                                  0x6768, fake_sla, nullptr, fake_sla_end);
        printf("send_da_sla rc=%d calls=%d ends=%d\n", rc, sla_calls, sla_ends);
        if (rc != 0 || sla_calls != 1 || sla_ends != 1 ||
            f.read_pos != f.rx.size() || f.zero_writes != 1) failures++;
    }
    // JUMP_DA (0xD5): echo, 4-byte address reply, status 0.
    {
        FakeIo f; f.rx.push_back(0xD5); put_be32(f.rx, 0x200000);
        put_be16(f.rx, 0);
        spft::BromIo io = make_io(f);
        int rc = spft::BromJumpDa(&io, 0x200000);
        printf("jump_da rc=%d\n", rc);
        if (rc != 0) failures++;
    }

    // XFlash DA bring-up after JUMP_DA: 0xC0, 2 status packets, then SYNC message.
    {
        FakeIo f; f.rx.push_back(0xC0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4); put_le32(f.rx, 0x434E5953u);
        spft::BromIo io = make_io(f);
        int rc = spft::DaSyncAfterJump(&io, 1, 1);
        printf("da_sync_after_jump rc=%d wrote=%zu read=%zu\n", rc, f.wrote.size(), f.read_pos);
        if (rc != 0 || f.wrote.size() != 96 || f.read_pos != f.rx.size()) failures++;
        // First XFlash packet must be SYNC_SIGNAL in a 12-byte little-endian header.
        if (f.wrote.size() >= 16 &&
            !(f.wrote[0] == 0xEF && f.wrote[1] == 0xEE && f.wrote[2] == 0xEE && f.wrote[3] == 0xFE &&
              f.wrote[4] == 1 && f.wrote[8] == 4 && f.wrote[12] == 0x53 && f.wrote[13] == 0x59 &&
              f.wrote[14] == 0x4E && f.wrote[15] == 0x43)) failures++;
        // Second packet: a fresh 12-byte header followed by SETUP_ENVIRONMENT (0x010100).
        if (f.wrote.size() >= 32 &&
            !(f.wrote[16] == 0xEF && f.wrote[17] == 0xEE && f.wrote[18] == 0xEE && f.wrote[19] == 0xFE &&
              f.wrote[28] == 0x00 && f.wrote[29] == 0x01 && f.wrote[30] == 0x01 && f.wrote[31] == 0x00)) failures++;
    }
    // Same flow fails clearly when the DA does not send 0xC0.
    {
        FakeIo f; f.rx.push_back(0x00);
        spft::BromIo io = make_io(f);
        int rc = spft::DaSyncAfterJump(&io, 1, 1);
        printf("da_sync_bad rc=%d\n", rc);
        if (rc != -11) failures++;
    }

    // XFlash DEVICE_CTRL query: two status packets, response, final status.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 10);
        put_le16(f.rx, 0x6768); put_le16(f.rx, 0x8A00); put_le16(f.rx, 0xCA00);
        put_le16(f.rx, 0x0000); put_le16(f.rx, 0x0003);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashChipId id{};
        int rc = spft::XFlashGetChipId(&io, &id);
        printf("xflash_chip_id rc=%d code=0x%04x sub=0x%04x hwver=0x%04x swver=0x%04x evo=0x%04x wrote=%zu\n",
               rc, id.hw_code, id.hw_sub_code, id.hw_version, id.sw_version,
               id.chip_evolution, f.wrote.size());
        if (rc != 0 || id.hw_code != 0x6768 || id.hw_sub_code != 0x8A00 ||
            id.hw_version != 0xCA00 || id.sw_version != 0 || id.chip_evolution != 3 ||
            f.wrote.size() != 32) failures++;
        if (f.wrote.size() >= 32 &&
            !(f.wrote[12] == 0x09 && f.wrote[13] == 0x00 && f.wrote[14] == 0x01 && f.wrote[15] == 0x00 &&
              f.wrote[28] == 0x0D && f.wrote[29] == 0x00 && f.wrote[30] == 0x04 && f.wrote[31] == 0x00)) failures++;
    }
    // DA version and connection agent are text DEVICE_CTRL responses.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 9);
        append(f.rx, std::vector<unsigned char>{'D','A','_','v','5','.','2','4','0'});
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        char text[32] = {0}; size_t n = 0;
        int rc = spft::XFlashGetDaVersion(&io, text, sizeof(text), &n);
        printf("xflash_da_version rc=%d text=%s len=%zu wrote=%zu\n", rc, text, n, f.wrote.size());
        if (rc != 0 || std::strcmp(text, "DA_v5.240") != 0 || n != 9 || f.wrote.size() != 32) failures++;
    }
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
        append(f.rx, std::vector<unsigned char>{'b','r','o','m'});
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        char text[16] = {0}; size_t n = 0;
        int rc = spft::XFlashGetConnectionAgent(&io, text, sizeof(text), &n);
        printf("xflash_agent rc=%d text=%s len=%zu\n", rc, text, n);
        if (rc != 0 || std::strcmp(text, "brom") != 0 || n != 4) failures++;
    }
    // GET_EMMC_INFO (0x040001): 96-byte EMMC report.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 96);
        put_le32(f.rx, 1); put_le32(f.rx, 0x200);
        put_le64(f.rx, 0x400000); put_le64(f.rx, 0x800000);
        put_le64(f.rx, 0x100000); put_le64(f.rx, 0);
        put_le64(f.rx, 0); put_le64(f.rx, 0);
        put_le64(f.rx, 0x3000); put_le64(f.rx, 0x3A3E00000ull);
        put_le32(f.rx, 0x11223344); put_le32(f.rx, 0x55667788);
        put_le32(f.rx, 0x99AABBCC); put_le32(f.rx, 0xDDEEFF00);
        put_le64(f.rx, 0x0102030405060708ull);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashEmmcInfo e{};
        int rc = spft::XFlashGetEmmcInfo(&io, &e);
        printf("xflash_emmc rc=%d type=%u user=0x%llx boot1=0x%llx fw=0x%llx\n",
               rc, e.type, (unsigned long long)e.user_size,
               (unsigned long long)e.boot1_size, (unsigned long long)e.fwver);
        if (rc != 0 || e.type != 1 || e.block_size != 0x200 ||
            e.boot1_size != 0x400000 || e.boot2_size != 0x800000 ||
            e.rpmb_size != 0x100000 || e.gp4_size != 0x3000 ||
            e.user_size != 0x3A3E00000ull || e.cid[0] != 0x11223344 ||
            e.cid[3] != 0xDDEEFF00 || e.fwver != 0x0102030405060708ull ||
            f.wrote.size() != 32) failures++;
    }
    // GET_UFS_INFO (0x040004): type/block size, LU2/LU1/LU0 sizes, CID.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 48);
        put_le32(f.rx, 2); put_le32(f.rx, 0x1000);
        put_le64(f.rx, 0x100); put_le64(f.rx, 0x200); put_le64(f.rx, 0x400);
        put_le32(f.rx, 0x01020304); put_le32(f.rx, 0x05060708);
        put_le32(f.rx, 0x090A0B0C); put_le32(f.rx, 0x0D0E0F10);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashUfsInfo u{};
        int rc = spft::XFlashGetUfsInfo(&io, &u);
        printf("xflash_ufs rc=%d type=%u lu0=0x%llx lu1=0x%llx lu2=0x%llx\n",
               rc, u.type, (unsigned long long)u.lu0_size,
               (unsigned long long)u.lu1_size, (unsigned long long)u.lu2_size);
        if (rc != 0 || u.type != 2 || u.block_size != 0x1000 ||
            u.lu0_size != 0x400 || u.lu1_size != 0x200 || u.lu2_size != 0x100 ||
            u.cid[0] != 0x01020304 || u.cid[3] != 0x0D0E0F10 ||
            f.wrote.size() != 32) failures++;
    }
    // GET_NAND_INFO (0x040002): 45-byte NAND report.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 45);
        put_le32(f.rx, 3); put_le32(f.rx, 0x800);
        put_le32(f.rx, 0x20000); put_le32(f.rx, 0x40);
        put_le64(f.rx, 0x4000000ull); put_le64(f.rx, 0x3F00000ull);
        f.rx.push_back(1);
        for (int i = 0; i < 12; ++i) f.rx.push_back((unsigned char)(0x10 + i));
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashNandInfo n{};
        int rc = spft::XFlashGetNandInfo(&io, &n);
        printf("xflash_nand rc=%d type=%u page=%u total=0x%llx id0=0x%02x\n",
               rc, n.type, n.page_size, (unsigned long long)n.total_size, n.nand_id[0]);
        if (rc != 0 || n.type != 3 || n.page_size != 0x800 ||
            n.block_size != 0x20000 || n.spare_size != 0x40 ||
            n.total_size != 0x4000000ull || n.available_size != 0x3F00000ull ||
            n.bmt_exist != 1 || n.nand_id[0] != 0x10 || n.nand_id[11] != 0x1B ||
            f.wrote.size() != 32) failures++;
    }
    // GET_NOR_INFO (0x040003): 16-byte NOR report.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 16);
        put_le32(f.rx, 4); put_le32(f.rx, 0x100);
        put_le64(f.rx, 0x2000000ull);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashNorInfo n{};
        int rc = spft::XFlashGetNorInfo(&io, &n);
        printf("xflash_nor rc=%d type=%u page=%u size=0x%llx\n",
               rc, n.type, n.page_size, (unsigned long long)n.available_size);
        if (rc != 0 || n.type != 4 || n.page_size != 0x100 ||
            n.available_size != 0x2000000ull || f.wrote.size() != 32) failures++;
    }
    // GET_RAM_INFO (0x04000C): 24-byte (32-bit) SRAM/DRAM report.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 24);
        put_le32(f.rx, 1); put_le32(f.rx, 0x00100000); put_le32(f.rx, 0x40000);
        put_le32(f.rx, 2); put_le32(f.rx, 0x40000000); put_le32(f.rx, 0x40000000);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashRamInfo r{};
        int rc = spft::XFlashGetRamInfo(&io, &r);
        printf("xflash_ram32 rc=%d sram=0x%llx dram=0x%llx type=%u\n",
               rc, (unsigned long long)r.sram_size,
               (unsigned long long)r.dram_size, r.dram_type);
        if (rc != 0 || r.sram_type != 1 || r.sram_size != 0x40000 ||
            r.dram_type != 2 || r.dram_base != 0x40000000ull ||
            r.dram_size != 0x40000000ull || f.wrote.size() != 32) failures++;
    }
    // GET_RAM_INFO 64-bit response variant (48 bytes).
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 48);
        put_le64(f.rx, 1); put_le64(f.rx, 0x100000); put_le64(f.rx, 0x40000);
        put_le64(f.rx, 2); put_le64(f.rx, 0x40000000ull);
        put_le64(f.rx, 0x80000000ull);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashRamInfo r{};
        int rc = spft::XFlashGetRamInfo(&io, &r);
        printf("xflash_ram64 rc=%d sram=0x%llx dram=0x%llx\n",
               rc, (unsigned long long)r.sram_size,
               (unsigned long long)r.dram_size);
        if (rc != 0 || r.sram_type != 1 || r.sram_size != 0x40000 ||
            r.dram_type != 2 || r.dram_base != 0x40000000ull ||
            r.dram_size != 0x80000000ull || f.wrote.size() != 32) failures++;
    }
    // Malformed GET_RAM_INFO payload must be rejected.
    {
        FakeIo f;
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 12);
        put_le32(f.rx, 1); put_le32(f.rx, 2); put_le32(f.rx, 3);
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2); put_le16(f.rx, 0);
        spft::BromIo io = make_io(f);
        spft::XFlashRamInfo r{};
        int rc = spft::XFlashGetRamInfo(&io, &r);
        printf("xflash_ram_short rc=%d\n", rc);
        if (rc == 0) failures++;
    }
    // XFlash READ_DATA (0x010005): two statuses, one data packet, DATA_ACK,
    // then the final 4-byte completion flag.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status();
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 10);
        for (int i = 0; i < 10; ++i) f.rx.push_back((unsigned char)(0x30 + i));
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
        put_le32(f.rx, 0);
        spft::BromIo io = make_io(f);
        std::vector<unsigned char> got;
        struct Sink {
            static int run(void *ctx, const uint8_t *data, size_t n) {
                auto *v = (std::vector<unsigned char> *)ctx;
                v->insert(v->end(), data, data + n);
                return 0;
            }
        };
        int rc = spft::XFlashReadData(&io, 1, 8, 0x1400000ull, 10,
                                      &Sink::run, &got);
        printf("xflash_read_data rc=%d got=%zu first=0x%02x\n",
               rc, got.size(), got.empty() ? 0 : got[0]);
        if (rc != 0 || got.size() != 10 || got[0] != 0x30 || got[9] != 0x39)
            failures++;
    }
    // XFlash WRITE_DATA (0x010004): command/status, 56-byte parameter/status,
    // then [zero u32][checksum u32][512-byte data]/status and final status.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status(); add_status();
        spft::BromIo io = make_io(f);
        std::vector<uint8_t> payload(512, 0x5A);
        int rc = spft::XFlashWriteData(&io, 1, 8, 0x1400000,
                                       payload.data(), payload.size());
        printf("xflash_write_data rc=%d wrote=%zu\n", rc, f.wrote.size());
        // 640 bytes for WRITE_DATA + 16 bytes for the trailing
        // CC_OPTIONAL_DOWNLOAD_ACT DEVICE_CTRL introduced by build66.
        if (rc != 0 || f.wrote.size() != 656) failures++;
    }
    // XFlash FORMAT (0x010003): command/status, 56-byte parameter/status,
    // STATUS_CONTINUE + wait-ms, ack, then STATUS_COMPLETE.
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        auto add_u32_status = [&f](uint32_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
            put_le32(f.rx, v);
        };
        add_u16_status(0); // command status
        add_u16_status(0); // send-parameter status (5.2404 capture)
        add_u32_status(0x40040004u);
        add_u32_status(5); // progress percentage
        add_u32_status(0x40040005u); // complete
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashFormat(&io, 1, 8, 0x1400000ull, 0x200000ull,
                                    2 /* NUTL_MARK_BAD_BLOCK */);
        printf("xflash_format rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 100) failures++;
        if (f.wrote.size() >= 16 &&
            !(f.wrote[12] == 0x03 && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00)) failures++;
        // Parameter starts at byte 28 (command flow header+u32, then the
        // 12-byte flow header); NandExtension.format_level is at +40.
        if (f.wrote.size() >= 69 && f.wrote[68] != 2) failures++;
    }

    // XFlash FORMAT_PARTITION (0x010006): DEVICE_CTRL + StartDlInfo (three
    // status reads including the extra one), FORMAT_PARTITION + status,
    // flow-framed name, progress tick+percent+ack, complete, DEVICE_CTRL +
    // EndDlInfo (three status reads).
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        auto add_u32_status = [&f](uint32_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
            put_le32(f.rx, v);
        };
        add_u16_status(0); add_u16_status(0); add_u16_status(0); // devctrl/start + extra
        add_u16_status(0);                                        // format partition
        add_u32_status(0x40040004u); add_u32_status(50);           // tick + percent
        add_u32_status(0x40040005u);                               // complete
        add_u16_status(0); add_u16_status(0); add_u16_status(0);   // end + extra
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashFormatPartition(&io, "boot");
        printf("xflash_format_partition rc=%d wrote=%zu\n", rc, f.wrote.size());
        // 5 command packets (80) + 12-byte name header + "boot" + one ack (16).
        if (rc != 0 || f.wrote.size() != 112) failures++;
        if (f.wrote.size() >= 112 &&
            !(f.wrote[12] == 0x09 && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00 &&
              f.wrote[28] == 0x01 && f.wrote[29] == 0x00 &&
              f.wrote[30] == 0x08 && f.wrote[31] == 0x00 &&
              f.wrote[44] == 0x06 && f.wrote[45] == 0x00 &&
              f.wrote[46] == 0x01 && f.wrote[47] == 0x00 &&
              f.wrote[48] == 0xEF && f.wrote[56] == 4 && f.wrote[59] == 0 &&
              f.wrote[60] == 'b' && f.wrote[61] == 'o' &&
              f.wrote[62] == 'o' && f.wrote[63] == 't' &&
              f.wrote[108] == 0x02 && f.wrote[109] == 0x00 &&
              f.wrote[110] == 0x08 && f.wrote[111] == 0x00)) failures++;
    }

    // DEVICE_CTRL parameter commands (reset key / checksum level): three
    // status packets, 48 bytes written in three 4-byte body packets.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status();
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetResetKey(&io, 0x68);
        printf("xflash_set_reset_key rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 48) failures++;
        if (f.wrote.size() >= 48 &&
            !(f.wrote[12] == 0x09 && f.wrote[13] == 0x00 &&
              f.wrote[28] == 0x04 && f.wrote[29] == 0x00 &&
              f.wrote[44] == 0x68)) failures++;
    }
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status();
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetChecksumLevel(&io, 0);
        printf("xflash_set_checksum_level rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 48) failures++;
    }
    // INIT_EXT_RAM: command/status, u32 length packet, EMI packet/status.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status();
        const uint8_t emi[8] = {1,2,3,4,5,6,7,8};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashInitExtRam(&io, emi, sizeof(emi));
        printf("xflash_init_ext_ram rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 52) failures++;
    }
    // BOOT_TO: command/status, <u64 addr,len> packet, payload packet/status,
    // then a 4-byte SYNC_SIGNAL status after the 500 ms boot delay.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status();
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
        put_le32(f.rx, 0x434E5953u);
        const uint8_t da2[4] = {0xAA, 0xBB, 0xCC, 0xDD};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashBootTo(&io, 0x40000000ull, da2, sizeof(da2));
        printf("xflash_boot_to rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 60 || f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() >= 48 &&
            !(f.wrote[12] == 0x08 && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00)) failures++;
    }
    // SLA_ENABLED_STATUS: DEVICE_CTRL query with a 4-byte little-endian flag.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status();
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
        put_le32(f.rx, 1);
        add_status();
        spft::BromIo io = make_io(f);
        uint32_t enabled = 0;
        int rc = spft::XFlashGetSlaEnabledStatus(&io, &enabled);
        printf("xflash_sla_status rc=%d enabled=%u\n", rc, enabled);
        if (rc != 0 || enabled != 1 || f.wrote.size() != 32) failures++;
    }

    // MEMORY_TEST (0xFE): raw big-endian stream, no Xiaomi flow header.
    // Basic PATTERN_TEST success:
    //   FE + dev(u32) + addr(u64) + size(u64) + io(u32) + method(u32)
    //      + pattern(u32), ack 'Z', final status 0.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 0u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        int rc = spft::XFlashMemoryTest(&io, 3u, 0x40000000ull, 0x100ull, 2u,
                                         1u, 0xA5A5A5A5u, nullptr, nullptr,
                                         &result, nullptr);
        printf("memory_test_pattern rc=%d wrote=%zu ret=0x%x\n", rc,
               f.wrote.size(), result.ret);
        if (rc != 0 || result.ret != 0 || f.wrote.size() != 33 ||
            f.read_pos != f.rx.size() || f.wrote[0] != 0xFE)
            failures++;
        if (f.wrote.size() == 33 &&
            !(f.wrote[1] == 0 && f.wrote[2] == 0 && f.wrote[3] == 0 &&
              f.wrote[4] == 3 && f.wrote[9] == 0x40 &&
              f.wrote[24] == 2 &&
              f.wrote[28] == 1 && f.wrote[29] == 0xA5 &&
              f.wrote[32] == 0xA5))
            failures++;
    }

    // Progress (0xBD1) and bad-block (0xBE5) reports: each has a value; the
    // progress callback runs for both and bad_block increments the count.
    {
        struct CallbackState {
            int progress_calls;
            unsigned int last_progress;
            int bad_block_calls;
            unsigned long long last_bad_block;
        } state = {0, 0, 0, 0};
        auto progress_cb = [](unsigned int value, unsigned long long,
                              unsigned long long, void *context) -> int {
            CallbackState *s = (CallbackState *)context;
            s->progress_calls++;
            s->last_progress = value;
            return 0;
        };
        auto bad_block_cb = [](unsigned long long address,
                               void *context) -> int {
            CallbackState *s = (CallbackState *)context;
            s->bad_block_calls++;
            s->last_bad_block = address;
            return 0;
        };
        spft::XFlashMemoryTestCallbacks callbacks;
        callbacks.progress = progress_cb;
        callbacks.progress_context = &state;
        callbacks.bad_block = bad_block_cb;
        callbacks.bad_block_context = &state;
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 0xBD1u);
        put_be32(f.rx, 5u);
        put_be32(f.rx, 0xBE5u);
        put_be32(f.rx, 0x1234u);
        put_be32(f.rx, 0u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        int rc = spft::XFlashMemoryTest(&io, 3u, 0ull, 0x100ull, 2u, 1u,
                                         0x5A5A5A5Au, nullptr, &callbacks,
                                         &result, nullptr);
        printf("memory_test_progress rc=%d ret=0x%x progress=%d bad=%d\n", rc,
               result.ret, state.progress_calls, state.bad_block_calls);
        if (rc != 0 || result.ret != 0 || result.num_bad_blocks != 1 ||
            state.progress_calls != 2 || state.last_progress != 0x1234u ||
            state.bad_block_calls != 1 ||
            state.last_bad_block != 0x1234ull || f.wrote.size() != 35)
            failures++;
    }

    // DUMP mode: packet length, payload, big-endian 16-bit checksum, ACK,
    // then the final status.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 4u);
        f.rx.push_back(1); f.rx.push_back(2);
        f.rx.push_back(3); f.rx.push_back(4);
        put_be16(f.rx, 10u);
        put_be32(f.rx, 0u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        unsigned char dump[4] = {0, 0, 0, 0};
        int rc = spft::XFlashMemoryTest(&io, 3u, 0x1000ull, 4ull, 2u, 0u,
                                         0u, dump, nullptr, &result, nullptr);
        printf("memory_test_dump rc=%d wrote=%zu bytes=%u%u%u%u\n", rc,
               f.wrote.size(), dump[0], dump[1], dump[2], dump[3]);
        if (rc != 0 || result.ret != 0 || f.wrote.size() != 34 ||
            f.read_pos != f.rx.size() || dump[0] != 1 || dump[1] != 2 ||
            dump[2] != 3 || dump[3] != 4 || f.wrote.back() != 0x5A)
            failures++;
    }

    // A bad checksum is NACKed and the same packet is read again.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 4u);
        f.rx.push_back(1); f.rx.push_back(2);
        f.rx.push_back(3); f.rx.push_back(4);
        put_be16(f.rx, 0u);                    // bad checksum
        f.rx.push_back(1); f.rx.push_back(2);
        f.rx.push_back(3); f.rx.push_back(4);
        put_be16(f.rx, 10u);                   // retransmit is good
        put_be32(f.rx, 0u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        unsigned char dump[4] = {0, 0, 0, 0};
        int rc = spft::XFlashMemoryTest(&io, 3u, 0ull, 4ull, 2u, 0u, 0u,
                                         dump, nullptr, &result, nullptr);
        printf("memory_test_dump_retry rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || result.ret != 0 || dump[3] != 4 ||
            f.wrote.size() != 35 || f.wrote[33] != 0xA5 ||
            f.wrote[34] != 0x5A)
            failures++;
    }

    // Stop flag set from the progress callback: send 0x96 and report 1000.
    {
        static int stop_flag = 0;
        auto stop_cb = [](unsigned int, unsigned long long,
                          unsigned long long, void *) -> int {
            stop_flag = 9876;
            return 0;
        };
        spft::XFlashMemoryTestCallbacks callbacks;
        callbacks.progress = stop_cb;
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 0xBD1u);
        put_be32(f.rx, 1u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        int rc = spft::XFlashMemoryTest(&io, 3u, 0ull, 0x100ull, 2u, 1u,
                                         0u, nullptr, &callbacks, &result,
                                         &stop_flag);
        printf("memory_test_stop rc=%d ret=%u wrote=%zu\n", rc, result.ret,
               f.wrote.size());
        if (rc != 0 || result.ret != 1000 || f.wrote.size() != 34 ||
            f.wrote.back() != 0x96)
            failures++;
    }

    // A non-'Z' response carries a big-endian DA error status.
    {
        FakeIo f;
        f.rx.push_back(0u);
        put_be32(f.rx, 0x40040001u);
        spft::BromIo io = make_io(f);
        spft::XFlashMemoryTestResult result;
        int rc = spft::XFlashMemoryTest(&io, 3u, 0ull, 0x100ull, 2u, 1u,
                                         0u, nullptr, nullptr, &result, nullptr);
        printf("memory_test_error rc=%d ret=0x%x\n", rc, result.ret);
        if (rc != 0 || result.ret != 0x40040001u ||
            f.read_pos != f.rx.size())
            failures++;
    }

    // Battery voltage: 0xD0 -> 0x5A -> big-endian millivolts.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 3980u);
        spft::BromIo io = make_io(f);
        uint32_t voltage = 0;
        int rc = spft::XFlashCheckBattery(&io, &voltage);
        printf("battery_check rc=%d voltage=%u wrote=%zu\n", rc, voltage,
               f.wrote.size());
        if (rc != 0 || voltage != 3980u || f.wrote.size() != 1 ||
            f.wrote[0] != 0xD0 || f.read_pos != f.rx.size())
            failures++;
    }

    // A non-0x5A answer means battery absent / unsupported.
    {
        FakeIo f;
        f.rx.push_back(0u);
        spft::BromIo io = make_io(f);
        uint32_t voltage = 1;
        int rc = spft::XFlashCheckBattery(&io, &voltage);
        printf("battery_unsupported rc=%d voltage=%u\n", rc, voltage);
        if (rc != -5 || voltage != 0 || f.wrote.size() != 1 ||
            f.wrote[0] != 0xD0 || f.read_pos != 1)
            failures++;
    }

    // USB high-speed switch: SWITCH_USB_SPEED flow command + status, then the
    // 4-byte 0x0E8D2001 flow payload + status.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu);
            put_le32(f.rx, 1);
            put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status();
        add_status();
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSwitchUsbSpeed(&io);
        printf("xflash_switch_usb_speed rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 32 ||
            f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() == 32 &&
            !(f.wrote[12] == 0x0B && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00 &&
              f.wrote[28] == 0x01 && f.wrote[29] == 0x20 &&
              f.wrote[30] == 0x8D && f.wrote[31] == 0x0E))
            failures++;
    }

    // Legacy WatchDog command: 0xDB, BE16 round(3000/15.6)=0xC0, BE32 flags.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashEnableWatchdog(&io, 3000, 0x0Fu);
        printf("watchdog_enable rc=%d wrote=%zu\n", rc, f.wrote.size());
        const unsigned char expected[7] = {
            0xDB, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x0F
        };
        if (rc != 0 || f.wrote.size() != sizeof(expected) ||
            f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() == sizeof(expected) &&
            !std::equal(f.wrote.begin(), f.wrote.end(), expected))
            failures++;
    }
    // A non-0x5A response is reported as a protocol error.
    {
        FakeIo f;
        f.rx.push_back(0x00);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashEnableWatchdog(&io, 3000, 0);
        printf("watchdog_unsupported rc=%d\n", rc);
        if (rc != -6 || f.wrote.size() != 7) failures++;
    }

    // Legacy ReadFlashInfo command: 0xA7, storage, 'Z', version=1, 0x1240
    // response bytes.  The response body is opaque at the protocol layer.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        f.rx.push_back(1);
        std::vector<unsigned char> body(0x1240, 0x5C);
        f.rx.insert(f.rx.end(), body.begin(), body.end());
        spft::BromIo io = make_io(f);
        std::vector<unsigned char> raw(0x1240, 0);
        uint8_t version = 0;
        int rc = spft::XFlashReadFlashInfo(&io, 2, &version, raw.data(),
                                           raw.size());
        printf("read_flash_info rc=%d version=%u wrote=%zu\n", rc, version,
               f.wrote.size());
        if (rc != 0 || version != 1 || raw[0] != 0x5C ||
            raw[0x123F] != 0x5C || f.wrote.size() != 2 ||
            f.wrote[0] != 0xA7 || f.wrote[1] != 2 ||
            f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx.push_back(0x00);
        spft::BromIo io = make_io(f);
        unsigned char raw[0x1240] = {0};
        uint8_t version = 0;
        int rc = spft::XFlashReadFlashInfo(&io, 2, &version, raw,
                                           sizeof(raw));
        printf("read_flash_info_unsupported rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != -6 || f.wrote.size() != 2) failures++;
    }

    // WriteCustFlashInfo: 0xA8, storage, 'Z', then exactly 0x80 payload bytes
    // and no trailing acknowledgement.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        spft::BromIo io = make_io(f);
        std::vector<unsigned char> data(0x80, 0x72);
        int rc = spft::XFlashWriteCustFlashInfo(&io, 2, data.data(),
                                                data.size());
        printf("write_cust_flash_info rc=%d wrote=%zu read_pos=%zu\n", rc,
               f.wrote.size(), f.read_pos);
        if (rc != 0 || f.wrote.size() != 0x82 || f.wrote[0] != 0xA8 ||
            f.wrote[1] != 2 || f.wrote[2] != 0x72 ||
            f.wrote.back() != 0x72 || f.read_pos != 1)
            failures++;
    }
    {
        FakeIo f;
        f.rx.push_back(0x00);
        spft::BromIo io = make_io(f);
        unsigned char data[0x80] = {0};
        int rc = spft::XFlashWriteCustFlashInfo(&io, 2, data, sizeof(data));
        printf("write_cust_flash_info_unsupported rc=%d\n", rc);
        if (rc != -6 || f.wrote.size() != 2) failures++;
    }

    // Legacy v1 OTP GetSize: command, one zero ack byte, BE32 size.
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x00, 0x10, 0x00};
        spft::BromIo io = make_io(f);
        uint32_t size = 0;
        int rc = spft::XFlashLegacyOtpGetSize(&io, 2, &size);
        printf("otp_get_size rc=%d size=0x%X wrote=%zu\n", rc, size,
               f.wrote.size());
        if (rc != 0 || size != 0x1000 || f.wrote.size() != 1 ||
            f.wrote[0] != 0x9B || f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x00, 0x04, 0x00};
        spft::BromIo io = make_io(f);
        uint32_t size = 0;
        int rc = spft::XFlashLegacyOtpGetSize(&io, 1, &size);
        printf("otp_get_size_nand rc=%d size=%u\n", rc, size);
        if (rc != 0 || size != 0x400 || f.wrote.size() != 1 ||
            f.wrote[0] != 0xEB)
            failures++;
    }

    // Legacy eMMC OTP read: cmd, BE32 offset, BE32 length, BE64 block number;
    // each byte is preceded by a zero status byte.
    {
        FakeIo f;
        f.rx = {0x00, 'A', 0x00, 'B', 0x00, 'C'};
        spft::BromIo io = make_io(f);
        unsigned char out[3] = {0};
        const uint64_t block = 0x0000000100000002ULL;
        int rc = spft::XFlashLegacyOtpRead(&io, 2, 0x10, 3, out, block);
        const unsigned char expected[17] = {
            0x9B, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02
        };
        printf("otp_read_emmc rc=%d text=%.3s wrote=%zu\n", rc, out,
               f.wrote.size());
        if (rc != 0 || out[0] != 'A' || out[1] != 'B' || out[2] != 'C' ||
            f.wrote.size() != sizeof(expected) ||
            !std::equal(f.wrote.begin(), f.wrote.end(), expected) ||
            f.read_pos != f.rx.size())
            failures++;
    }
    // NAND uses the 0xEB command family and transports two-byte words.
    {
        FakeIo f;
        f.rx = {0x00, 0x41, 0x42, 0x00, 0x43, 0x44};
        spft::BromIo io = make_io(f);
        unsigned char out[4] = {0};
        int rc = spft::XFlashLegacyOtpRead(&io, 1, 0x20, 4, out, 0);
        printf("otp_read_nand rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || out[0] != 0x41 || out[1] != 0x42 ||
            out[2] != 0x43 || out[3] != 0x44 || f.wrote.size() != 9 ||
            f.wrote[0] != 0xEB)
            failures++;
    }

    // Legacy eMMC OTP write: same header as read, 1-byte units, one BE32
    // status per unit.
    {
        FakeIo f;
        f.rx = {0, 0, 0, 0, 0, 0, 0, 0};
        spft::BromIo io = make_io(f);
        const unsigned char data[2] = {'X', 'Y'};
        int rc = spft::XFlashLegacyOtpWrite(&io, 2, 0x100, 2, data,
                                            0x0102030405060708ULL);
        printf("otp_write_emmc rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 19 || f.wrote[0] != 0x9C ||
            f.wrote[17] != 'X' || f.wrote[18] != 'Y' ||
            f.read_pos != f.rx.size())
            failures++;
    }
    // The legacy NAND write path sends each word high byte first.
    {
        FakeIo f;
        f.rx = {0, 0, 0, 0, 0, 0, 0, 0};
        spft::BromIo io = make_io(f);
        const unsigned char data[2] = {0x41, 0x42};
        int rc = spft::XFlashLegacyOtpWrite(&io, 1, 0x200, 2, data, 0);
        printf("otp_write_nand rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 11 || f.wrote[0] != 0xEC ||
            f.wrote[9] != 0x42 || f.wrote[10] != 0x41)
            failures++;
    }

    // Lock check reports the raw legacy status; 0xC39 means unlocked.
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x0C, 0x39};
        spft::BromIo io = make_io(f);
        uint32_t status = 0;
        int rc = spft::XFlashLegacyOtpLockCheck(&io, 2, 7, &status);
        printf("otp_lock_check rc=%d status=0x%X wrote=%zu\n", rc, status,
               f.wrote.size());
        if (rc != 0 || status != 0xC39 || f.wrote.size() != 9 ||
            f.wrote[0] != 0x9E || f.wrote[8] != 7 ||
            f.read_pos != f.rx.size())
            failures++;
    }
    // After an unlocked check the legacy lock path sends 0x9D and requires a
    // zero BE32 status.
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x0C, 0x39, 0x00, 0x00, 0x00, 0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashLegacyOtpLock(&io, 2, 0);
        printf("otp_lock rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 18 || f.wrote[0] != 0x9E ||
            f.wrote[9] != 0x9D || f.read_pos != f.rx.size())
            failures++;
    }
    // Already locked: check status 0xC65, no lock command is sent.
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x0C, 0x65};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashLegacyOtpLock(&io, 2, 0);
        printf("otp_lock_already rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 9 || f.wrote[0] != 0x9E)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashLegacyOtpCheckDevice(&io, 2);
        printf("otp_check_device_emmc rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 1 || f.wrote[0] != 0x99 ||
            f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x01};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashLegacyOtpCheckDevice(&io, 1);
        printf("otp_check_device_nand rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != -4 || f.wrote.size() != 1 || f.wrote[0] != 0xE9)
            failures++;
    }
    // Legacy DA finish command (0xD9): ACK, BE32 device status, ACK.
    {
        FakeIo f;
        f.rx = {0x5A, 0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashRehabilitate(&io, 0x00000007);
        printf("finish_cmd rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 5 || f.wrote[0] != 0xD9 ||
            f.wrote[1] != 0 || f.wrote[2] != 0 || f.wrote[3] != 0 ||
            f.wrote[4] != 7 || f.read_pos != f.rx.size())
            failures++;
    }
    // A missing first ACK must stop before sending the status word.
    {
        FakeIo f;
        f.rx = {0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashRehabilitate(&io, 7);
        printf("finish_cmd_bad_ack rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc == 0 || f.wrote.size() != 1 || f.wrote[0] != 0xD9)
            failures++;
    }
    // A missing second ACK is a failure, not a successful finish.
    {
        FakeIo f;
        f.rx = {0x5A, 0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashRehabilitate(&io, 7);
        printf("finish_cmd_bad_final_ack rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc == 0 || f.wrote.size() != 5)
            failures++;
    }
    // SetupUSBDL_EX sends 0x73, the HS flag, BE16 PID, BE16 VID, then reads
    // one 0x5A ACK (v1 FUN_10064830 / FUN_1004c6e0).
    {
        FakeIo f;
        f.rx = {0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetupUsbDlEx(&io, 1, 0x2001, 0x0E8D);
        printf("setup_usb_dl_ex rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 6 || f.wrote[0] != 0x73 ||
            f.wrote[1] != 1 || f.wrote[2] != 0x20 || f.wrote[3] != 0x01 ||
            f.wrote[4] != 0x0E || f.wrote[5] != 0x8D ||
            f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetupUsbDlEx(&io, 0, 0x0003, 0xF200);
        printf("setup_usb_dl_ex_full rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 6 || f.wrote[0] != 0x73 ||
            f.wrote[1] != 0 || f.wrote[2] != 0 || f.wrote[3] != 3 ||
            f.wrote[4] != 0xF2 || f.wrote[5] != 0)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetupUsbDlEx(&io, 1, 0x2001, 0x0E8D);
        printf("setup_usb_dl_ex_bad_ack rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc == 0 || f.wrote.size() != 6)
            failures++;
    }
    // DisableEMMCHWResetPin sends CMD_SDMMC_RESET_DIS_CMD (0x64) and expects
    // a single 0x5A ACK (v1 FUN_10051380 / FlashTool_DisableEMMCHWResetPin).
    {
        FakeIo f;
        f.rx = {0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashDisableEmmcHwResetPin(&io);
        printf("disable_emmc_hw_reset_pin rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 1 || f.wrote[0] != 0x64 ||
            f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashDisableEmmcHwResetPin(&io);
        printf("disable_emmc_hw_reset_pin_bad_ack rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc == 0 || f.wrote.size() != 1)
            failures++;
    }
    // 5.2404 FlashTool_SetEMMCHWResetPin -> device_control 0x103 ->
    // XFlash SetEmmcHwresetPin (0x020007): three status packets and a u32 body.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status();
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashSetEmmcHwResetPin(&io, 1);
        printf("set_emmc_hw_reset_pin rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 48 || f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() >= 48 &&
            !(f.wrote[12] == 0x09 && f.wrote[13] == 0x00 &&
              f.wrote[28] == 0x07 && f.wrote[29] == 0x00 &&
              f.wrote[30] == 0x02 && f.wrote[31] == 0x00 &&
              f.wrote[44] == 0x01 && f.wrote[45] == 0x00 &&
              f.wrote[46] == 0x00 && f.wrote[47] == 0x00))
            failures++;
    }

    // XFlash GetRpmbStatus (0x040010): DEVICE_CTRL handshake, then a data
    // packet carrying the flash_hw_status_e value, and a final status packet.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        auto add_data = [&f](uint32_t value) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
            put_le32(f.rx, value);
        };
        add_status(); add_status(); add_data(0x11); add_status();
        spft::BromIo io = make_io(f);
        uint32_t rpmb_status = 0;
        int rc = spft::XFlashGetRpmbStatus(&io, &rpmb_status);
        printf("get_rpmb_status rc=%d status=0x%X wrote=%zu\n", rc,
               rpmb_status, f.wrote.size());
        if (rc != 0 || rpmb_status != 0x11 || f.wrote.size() != 32 ||
            f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() >= 32 &&
            !(f.wrote[12] == 0x09 && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00 &&
              f.wrote[28] == 0x10 && f.wrote[29] == 0x00 &&
              f.wrote[30] == 0x04 && f.wrote[31] == 0x00))
            failures++;
    }
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status();
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 3);
        f.rx.push_back(0x10); f.rx.push_back(0x11); f.rx.push_back(0x12);
        add_status();
        spft::BromIo io = make_io(f);
        uint32_t rpmb_status = 0xAAAAAAAAu;
        int rc = spft::XFlashGetRpmbStatus(&io, &rpmb_status);
        printf("get_rpmb_status_bad_length rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != -3 || rpmb_status != 0xAAAAAAAAu || f.wrote.size() != 32)
            failures++;
    }

    // Legacy DA IMEI/PID/SWV read (0xA6).  ACK 'Z' is followed by fixed
    // 16/64/128-byte fields; a non-'Z' ACK carries a BE32 status.
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        for (int i = 0; i < 16; ++i) f.rx.push_back((unsigned char)(0x10 + i));
        for (int i = 0; i < 64; ++i) f.rx.push_back((unsigned char)(0x40 + i));
        for (int i = 0; i < 128; ++i) f.rx.push_back((unsigned char)(0x80 + i));
        spft::BromIo io = make_io(f);
        uint8_t imei[16] = {}, pid[64] = {}, swv[128] = {};
        int rc = spft::XFlashReadImeiPidSwv(&io, imei, pid, swv);
        printf("imei_pid_swv rc=%d wrote=%zu read=%zu\n", rc,
               f.wrote.size(), f.read_pos);
        if (rc != 0 || f.wrote.size() != 1 || f.wrote[0] != 0xA6 ||
            f.read_pos != f.rx.size() || imei[0] != 0x10 ||
            imei[15] != 0x1F || pid[0] != 0x40 || pid[63] != 0x7F ||
            swv[0] != 0x80 || swv[127] != 0xFF)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x00, 0x0C, 0x0D};
        spft::BromIo io = make_io(f);
        uint8_t imei[16] = {}, pid[64] = {}, swv[128] = {};
        int rc = spft::XFlashReadImeiPidSwv(&io, imei, pid, swv);
        printf("imei_pid_swv_status rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0xC0D || f.wrote.size() != 1 || f.wrote[0] != 0xA6 ||
            f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x10};
        spft::BromIo io = make_io(f);
        uint8_t imei[16] = {}, pid[64] = {}, swv[128] = {};
        int rc = spft::XFlashReadImeiPidSwv(&io, imei, pid, swv);
        printf("imei_pid_swv_truncated rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 4 || f.wrote.size() != 1)
            failures++;
    }

    // Legacy DA boot-loader security version read (0xBF).
    {
        FakeIo f;
        f.rx = {0x5A, 0x12, 0x34, 0x56, 0x78};
        spft::BromIo io = make_io(f);
        uint32_t version = 0;
        int rc = spft::XFlashGetPlSecVersion(&io, &version);
        printf("pl_sec_version rc=%d version=0x%08X wrote=%zu\n", rc, version,
               f.wrote.size());
        if (rc != 0 || version != 0x12345678u || f.wrote.size() != 1 ||
            f.wrote[0] != 0xBF || f.read_pos != f.rx.size())
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x00, 0x0C, 0x0D};
        spft::BromIo io = make_io(f);
        uint32_t version = 0xAAAAAAAAu;
        int rc = spft::XFlashGetPlSecVersion(&io, &version);
        printf("pl_sec_version_ack rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc == 0 || version != 0xAAAAAAAAu || f.wrote.size() != 1 ||
            f.wrote[0] != 0xBF)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x12, 0x34};
        spft::BromIo io = make_io(f);
        uint32_t version = 0;
        int rc = spft::XFlashGetPlSecVersion(&io, &version);
        printf("pl_sec_version_truncated rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc == 0 || f.wrote.size() != 1)
            failures++;
    }

    // Legacy DA EnableDRAM (0xE8), matching v1 DA_cmd::CMD_EnableDRAM.
    {
        FakeIo f;
        f.rx = {0x5A, 0x00, 0x00, 0x00, 0x40,
                0x07, 0xE0,
                0x00, 0x00, 0x00, 0x00,
                0x03, 0x02,
                0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
        spft::BromIo io = make_io(f);
        uint8_t config[0x40];
        for (uint32_t i = 0; i < sizeof(config); ++i)
            config[i] = (uint8_t)i;
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 7, config, sizeof(config),
                                        0x80000001u, &info);
        printf("enable_dram rc=%d status=0x%X type=%u cs=%u size=0x%llX wrote=%zu\n",
               rc, info.status, info.type, info.chip_select,
               (unsigned long long)info.size, f.wrote.size());
        if (rc != 0 || info.status != 0 || info.type != 3 ||
            info.chip_select != 2 ||
            info.size != 0x0000000100000000ull ||
            f.wrote.size() != 75 || f.wrote[0] != 0xE8 ||
            f.wrote[1] != 0 || f.wrote[2] != 0 ||
            f.wrote[3] != 0 || f.wrote[4] != 7 ||
            f.wrote[5] != 0x5A || f.wrote[70] != 0x5A ||
            f.wrote[71] != 0x80 || f.wrote[72] != 0 ||
            f.wrote[73] != 0 || f.wrote[74] != 1)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00};
        spft::BromIo io = make_io(f);
        uint8_t config[0x40] = {};
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 7, config, sizeof(config),
                                        0x80000001u, &info);
        printf("enable_dram_bad_ack rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 6 || f.wrote.size() != 5)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x00, 0x00, 0x00, 0x3F};
        spft::BromIo io = make_io(f);
        uint8_t config[0x40] = {};
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 7, config, sizeof(config),
                                        0x80000001u, &info);
        printf("enable_dram_length_mismatch rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0x0D || f.wrote.size() != 6 || f.wrote[5] != 0xA5)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x00, 0x00, 0x00, 0x40, 0xAA, 0xBB};
        spft::BromIo io = make_io(f);
        uint8_t config[0x40];
        for (uint32_t i = 0; i < sizeof(config); ++i)
            config[i] = (uint8_t)i;
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 7, config, sizeof(config),
                                        0x80000001u, &info);
        printf("enable_dram_bad_checksum rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0x11 || f.wrote.size() != 71 || f.wrote[70] != 0xA5)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x00, 0x00, 0x00, 0x00, 0x03, 0x02,
                0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00};
        spft::BromIo io = make_io(f);
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 99, NULL, 0, 0x80000001u,
                                        &info);
        printf("enable_dram_unknown_version rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || info.type != 3 || info.chip_select != 2 ||
            info.size != 0x10000000ull || f.wrote.size() != 9)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x00, 0x00, 0x12, 0x34};
        spft::BromIo io = make_io(f);
        spft::XFlashDramInfo info{};
        int rc = spft::XFlashEnableDram(&io, 99, NULL, 0, 0x80000001u,
                                        &info);
        printf("enable_dram_remote_status rc=%d status=0x%X wrote=%zu\n",
               rc, info.status, f.wrote.size());
        if (rc != 0x1234 || info.status != 0x1234 || f.wrote.size() != 9)
            failures++;
    }

    // Legacy DA UpdateFlashToolCfg (0xE1), recovered from v1
    // DA_cmd::CMD_UpdateFlashToolCfg (FUN_1005d9b0).
    {
        FakeIo f;
        f.rx = {0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashUpdateFlashToolConfig(&io, 0x12345678u);
        printf("update_flash_tool_cfg rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 5 || f.wrote[0] != 0xE1 ||
            f.wrote[1] != 0x12 || f.wrote[2] != 0x34 ||
            f.wrote[3] != 0x56 || f.wrote[4] != 0x78)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x00};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashUpdateFlashToolConfig(&io, 0xCAFEBABEu);
        printf("update_flash_tool_cfg_no_change rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 5)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x00, 0x00, 0x00, 0x12, 0x34};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashUpdateFlashToolConfig(&io, 1);
        printf("update_flash_tool_cfg_remote_status rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0x1234 || f.wrote.size() != 1)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A, 0x5A, 0x00, 0x00, 0x00, 0xAB, 0xCD};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashUpdateFlashToolConfig(&io, 0x55AA55AAu);
        printf("update_flash_tool_cfg_phase_status rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0xABCD || f.wrote.size() != 5)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0x5A};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashUpdateFlashToolConfig(&io, 0);
        printf("update_flash_tool_cfg_truncated rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 6 || f.wrote.size() != 5)
            failures++;
    }

    // Legacy DA POST_PROCESS (0xD1), recovered from v1
    // DA_cmd::CMD_PostProcess (FUN_1005cb90).
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 1);
        f.rx.push_back(0x5A); // SEC_INFO header found
        f.rx.push_back(0x5A); // SEC_INFO hash done
        f.rx.push_back(0x5A); // SEC_RO hash done
        f.rx.push_back(1);    // CODE_MAC_NUM
        f.rx.push_back(0x5A); // one CODE_MAC completion
        f.rx.push_back(0x5A); // backup done
        f.rx.push_back(0x5A); // wait ack
        f.rx.push_back(0x5A); // erase done
        f.rx.push_back(0x5A); // update MAC done
        put_be32(f.rx, 0);    // download status
        spft::BromIo io = make_io(f);
        g_post_init_calls = 0;
        g_post_progress_count = 0;
        g_post_init_arg = nullptr;
        g_post_progress_arg = nullptr;
        std::memset(g_post_progress, 0, sizeof(g_post_progress));
        int rc = spft::XFlashPostProcess(
            &io, post_init_cb, (void *)0x1234, post_progress_cb,
            (void *)0x5678);
        printf("post_process rc=%d wrote=%zu init=%d progress=%d\n", rc,
               f.wrote.size(), g_post_init_calls, g_post_progress_count);
        if (rc != 0 || f.wrote.size() != 1 || f.wrote[0] != 0xD1 ||
            g_post_init_calls != 1 || g_post_init_arg != (void *)0x1234 ||
            g_post_progress_count != 3 || g_post_progress[0] != 33 ||
            g_post_progress[1] != 100 || g_post_progress[2] != 133 ||
            g_post_progress_arg != (void *)0x5678)
            failures++;
    }
    {
        FakeIo f;
        f.rx = {0xA5};
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashPostProcess(&io, nullptr, nullptr, nullptr,
                                         nullptr);
        printf("post_process_bypass_a5 rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 1 || f.wrote[0] != 0xD1)
            failures++;
    }
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 1);
        f.rx.push_back(0x00);
        put_be32(f.rx, 0xBFD);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashPostProcess(&io, nullptr, nullptr, nullptr,
                                         nullptr);
        printf("post_process_bypass_bfd rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0 || f.wrote.size() != 1)
            failures++;
    }
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 1);
        f.rx.push_back(0x00);
        put_be32(f.rx, 0x1234);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashPostProcess(&io, nullptr, nullptr, nullptr,
                                         nullptr);
        printf("post_process_remote_status rc=0x%X wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != 0x1234 || f.wrote.size() != 1)
            failures++;
    }
    {
        FakeIo f;
        f.rx.push_back(0x5A);
        put_be32(f.rx, 1);
        f.rx.push_back(0x5A);
        f.rx.push_back(0x5A);
        f.rx.push_back(0x5A);
        f.rx.push_back(0);    // CODE_MAC_NUM = 0
        f.rx.push_back(0x5A); // backup done
        f.rx.push_back(0x5A); // wait ack
        f.rx.push_back(0x5A); // erase done
        f.rx.push_back(0x5A); // update MAC done
        put_be32(f.rx, 0);
        spft::BromIo io = make_io(f);
        g_post_progress_count = 0;
        int rc = spft::XFlashPostProcess(&io, nullptr, nullptr,
                                         post_progress_cb, nullptr);
        printf("post_process_zero_mac rc=%d progress=%d\n", rc,
               g_post_progress_count);
        if (rc != 0 || g_post_progress_count != 2)
            failures++;
    }

    // XFlash READ_EFUSE (0x01000F), following Penumbra's read_data layout.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        auto add_data = [&f](size_t length) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1);
            put_le32(f.rx, (uint32_t)length);
            for (size_t i = 0; i < length; ++i)
                f.rx.push_back((unsigned char)(0x50 + i));
        };
        add_status();
        add_status();
        add_data(0x100);
        add_status();
        spft::BromIo io = make_io(f);
        std::vector<unsigned char> out(0x100, 0);
        size_t out_len = 0;
        int rc = spft::XFlashReadEfuse(&io, out.data(), out.size(), &out_len);
        printf("read_efuse rc=%d len=%zu wrote=%zu\n", rc, out_len,
               f.wrote.size());
        if (rc != 0 || out_len != 0x100 || out[0] != 0x50 ||
            out[0xFF] != 0x4F || f.wrote.size() != (16 + 12 + 0xF8 + 16) ||
            f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() >= 32 &&
            !(f.wrote[12] == 0x0F && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00))
            failures++;
    }
    {
        FakeIo f;
        spft::BromIo io = make_io(f);
        unsigned char out[0x42D4] = {0};
        size_t out_len = 0;
        int rc = spft::XFlashReadEfuse(&io, out, sizeof(out), &out_len);
        printf("read_efuse_short_io rc=%d\n", rc);
        if (rc == 0 || out_len != 0)
            failures++;
    }
    {
        // A payload larger than the caller's capacity must not be truncated.
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status();
        put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1);
        put_le32(f.rx, 3);
        f.rx.push_back(1); f.rx.push_back(2); f.rx.push_back(3);
        spft::BromIo io = make_io(f);
        unsigned char out[2] = {0};
        size_t out_len = 0;
        int rc = spft::XFlashReadEfuse(&io, out, sizeof(out), &out_len);
        printf("read_efuse_small_buffer rc=%d\n", rc);
        if (rc != -8 || out_len != 0)
            failures++;
    }

    // XFlash WRITE_EFUSE (0x01000E) requires the exact 0x42D4 image and
    // reads two status packets after the two flow packets.
    {
        FakeIo f;
        auto add_status = [&f]() {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, 0);
        };
        add_status(); add_status(); add_status();
        spft::BromIo io = make_io(f);
        std::vector<uint8_t> image(0x42D4, 0x3C);
        int rc = spft::XFlashWriteEfuse(&io, image.data(), image.size());
        printf("write_efuse rc=%d wrote=%zu\n", rc, f.wrote.size());
        if (rc != 0 ||
            f.wrote.size() != 16 + 12 + 0x42D4 + 12 + 0xF8 ||
            f.read_pos != f.rx.size())
            failures++;
        if (f.wrote.size() >= 16 &&
            !(f.wrote[12] == 0x0E && f.wrote[13] == 0x00 &&
              f.wrote[14] == 0x01 && f.wrote[15] == 0x00))
            failures++;
    }
    {
        FakeIo f;
        spft::BromIo io = make_io(f);
        unsigned char image[0x42D4] = {0};
        int rc = spft::XFlashWriteEfuse(&io, image, 16);
        printf("write_efuse_short_buffer rc=%d wrote=%zu\n", rc,
               f.wrote.size());
        if (rc != -2 || f.wrote.size() != 0)
            failures++;
    }

    printf("failures before write_image61=%d\n", failures);
    // 5.2404 CMD_SDMMC_WriteImage (0x61): image header, per-packet ACK and
    // checksum flow, then the whole-image checksum verification response.
    {
        FakeIo f;
        put_be32(f.rx, 0x200); // DA result from FUN_1004c7c0
        f.rx.push_back(0x5A);
        f.rx.push_back(0x69);  // first packet accepted
        f.rx.push_back(0x69);  // second packet accepted
        std::vector<uint8_t> data(0x400, 0x01);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashWriteImage61(&io, 8, 0x123456789ABCDEF0ULL,
                                           data.data(), data.size(), 5, 3);
        // MT6765 has connection+0x30 == 0: 5.2404 does not send phone info.
        // 5.2404's 0x53b00 returns right after the last 'i' ACK; there is
        // no whole-image checksum sent after the packet loop.
        const size_t expected_wrote = 1 + 1 + 1 + 8 + 8 + 1 + 1 +
                                      2 * (1 + 0x200 + 2);
        printf("write_image61 rc=%d wrote=%zu expected=%zu failures_after=%d\n", rc,
               f.wrote.size(), expected_wrote, failures);
        printf("write_image61 vals 17=%u 18=%u 35=%u 36=%u 37=%u 550=%u 551=%u read=%zu/%zu\n",
               f.wrote[17], f.wrote[18], f.wrote[35], f.wrote[36],
               f.wrote[37], f.wrote[550], f.wrote[551], f.read_pos, f.rx.size());
        if (rc != 0 || f.wrote.size() != expected_wrote ||
            f.read_pos != f.rx.size() || f.wrote[0] != 0x61 ||
            f.wrote[1] != 0 || f.wrote[2] != 8 ||
            f.wrote[19] != 5 || f.wrote[20] != 3 ||
            f.wrote[21] != 0x5A || f.wrote[534] != 0x02 ||
            f.wrote[535] != 0x00)
            failures++;
    }

    // FlashtoollibEx Cmd.DOWNLOAD (0x010001), captured from Windows 5.2404:
    // GET_PACKET_LENGTH returns 2 MiB, then name, u64 length and per-chunk
    // [zero u32][sum u32][data].  No WRITE_DATA and no sparse expansion.
    {
        FakeIo f;
        auto add_hdr = [&f](uint32_t n) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, n);
        };
        auto add_status = [&f, &add_hdr]() {
            add_hdr(2); put_le16(f.rx, 0);
        };
        auto add_data = [&f, &add_hdr](const std::vector<unsigned char> &p) {
            add_hdr((uint32_t)p.size()); append(f.rx, p);
        };
        std::vector<unsigned char> lens;
        put_le32(lens, 0x200000u); put_le32(lens, 0x200000u);
        add_status(); add_status(); add_data(lens); add_status();
        add_status(); add_status(); add_status(); add_status(); add_status();

        std::vector<unsigned char> img(1200, 0x7f);
        img[0] = 0x11;
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashDownloadImage(&io, "boot", img.data(),
                                           img.size(), nullptr, nullptr, 1024);
        uint32_t sum = 0;
        for (size_t i = 0; i < 1024; ++i) sum += img[i];
        sum &= 0xffffu;
        uint32_t sent_sum = 0;
        if (f.wrote.size() > 115)
            sent_sum = (uint32_t)f.wrote[112] |
                       ((uint32_t)f.wrote[113] << 8) |
                       ((uint32_t)f.wrote[114] << 16) |
                       ((uint32_t)f.wrote[115] << 24);
        printf("xflash_download_image rc=%d wrote=%zu read=%zu/%zu sum=0x%x\n",
               rc, f.wrote.size(), f.read_pos, f.rx.size(), sent_sum);
        if (rc != 0 || f.wrote.size() != 1372 ||
            f.read_pos != f.rx.size() ||
            !(f.wrote.size() >= 116 &&
              f.wrote[44] == 0x01 && f.wrote[45] == 0x00 &&
              f.wrote[46] == 0x01 && f.wrote[47] == 0x00 &&
              std::memcmp(&f.wrote[60], "boot", 4) == 0 &&
              f.wrote[76] == (unsigned char)(img.size() & 0xff) &&
              f.wrote[77] == (unsigned char)((img.size() >> 8) & 0xff) &&
              sent_sum == sum))
            failures++;
    }

    // FlashtoollibEx pre-format handshake: 0x020005 returns a single
    // 0xC0010004 code (accepted, not read as an error status), then
    // 0x080001 has two zero status packets. This matches the 5.2404 USB
    // capture used to drive the new EMMC DOWNLOAD flow.
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        auto add_u32_status = [&f](uint32_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
            put_le32(f.rx, v);
        };
        add_u16_status(0);
        add_u32_status(0xC0010004u);
        add_u16_status(0);
        add_u16_status(0);
        add_u16_status(0);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashFormatBegin(&io);
        printf("xflash_format_begin rc=%d wrote=%zu read=%zu/%zu\n",
               rc, f.wrote.size(), f.read_pos, f.rx.size());
        if (rc != 0 || f.wrote.size() != 64 ||
            f.read_pos != f.rx.size()) failures++;
    }

    // 0x010002 PGPT read: length packet before data (the host zero ACK is
    // after the data), matching the captured frame order.
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        auto add_data = [&f](const std::vector<unsigned char> &p) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1);
            put_le32(f.rx, (uint32_t)p.size()); append(f.rx, p);
        };
        std::vector<unsigned char> dat(32);
        for (size_t i = 0; i < dat.size(); ++i) dat[i] = (unsigned char)(i + 3);
        std::vector<unsigned char> len_bytes;
        put_le32(len_bytes, (uint32_t)dat.size());
        put_le32(len_bytes, 0);
        add_u16_status(0); add_u16_status(0);
        add_data(len_bytes); add_u16_status(0);
        add_data(dat); add_u16_status(0);
        spft::BromIo io = make_io(f);
        std::vector<uint8_t> got;
        int rc = spft::XFlashReadPartitionTable(&io, "PGPT", &got);
        printf("xflash_read_partition_table rc=%d wrote=%zu got=%zu\n",
               rc, f.wrote.size(), got.size());
        if (rc != 0 || got != dat || f.wrote.size() != 48 ||
            f.read_pos != f.rx.size()) failures++;
    }

    // Standard DEVICE_CTRL query used immediately before each PGPT read
    // (0x040009 returns a u32 payload and is wrapped by 0x010009).
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        auto add_data = [&f](uint32_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 4);
            put_le32(f.rx, v);
        };
        add_u16_status(0); add_u16_status(0);
        add_data(0x64); add_u16_status(0);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashDeviceCtrlQueryNoParam(&io, 0x040009u);
        printf("xflash_device_ctrl_query rc=%d wrote=%zu\n",
               rc, f.wrote.size());
        if (rc != 0 || f.wrote.size() != 32 ||
            f.read_pos != f.rx.size()) failures++;
    }

    // Exact tail observed after the last 0x010001 DOWNLOAD in download.pcapng:
    // DEVICE_CTRL + status, 0x080005 + two statuses, SHUTDOWN 0x010007 +
    // status, then a 28-byte all-zero payload + status. This is what leaves
    // download mode after flashing; without it the phone sits in preloader.
    {
        FakeIo f;
        auto add_u16_status = [&f](uint16_t v) {
            put_le32(f.rx, 0xFEEEEEEFu); put_le32(f.rx, 1); put_le32(f.rx, 2);
            put_le16(f.rx, v);
        };
        for (int i = 0; i < 5; ++i) add_u16_status(0);
        spft::BromIo io = make_io(f);
        int rc = spft::XFlashFinishDownload(&io);
        printf("xflash_finish_download rc=%d wrote=%zu read=%zu/%zu\n",
               rc, f.wrote.size(), f.read_pos, f.rx.size());
        if (rc != 0 || f.wrote.size() != 88 ||
            f.read_pos != f.rx.size() ||
            f.wrote[12] != 0x09 || f.wrote[13] != 0x00 ||
            f.wrote[14] != 0x01 || f.wrote[15] != 0x00 ||
            f.wrote[28] != 0x05 || f.wrote[29] != 0x00 ||
            f.wrote[30] != 0x08 || f.wrote[31] != 0x00 ||
            f.wrote[44] != 0x07 || f.wrote[45] != 0x00 ||
            f.wrote[46] != 0x01 || f.wrote[47] != 0x00 ||
            f.wrote[56] != 28)
            failures++;
        for (size_t i = 60; i < f.wrote.size(); ++i)
            if (f.wrote[i] != 0) failures++;
    }

    printf("RESULT=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
