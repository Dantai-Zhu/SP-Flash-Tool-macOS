#include "BromProtocol.h"

#include <cstring>
#include <thread>
#include <chrono>
#include <vector>

namespace spft {
namespace {

void put_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

void put_be16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

void put_le64(uint8_t *p, uint64_t value)
{
    put_le32(p, (uint32_t)value);
    put_le32(p + 4, (uint32_t)(value >> 32));
}

uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

bool write_all(BromIo *io, const uint8_t *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        size_t n = 0;
        if (io->write(io->context, data + done, length - done, &n) != 0 || n == 0)
            return false;
        done += n;
    }
    return true;
}

bool write_zlp(BromIo *io)
{
    size_t n = 0;
    return io->write(io->context, nullptr, 0, &n) == 0;
}

static size_t g_read_exact_last_done = 0;
static size_t g_read_exact_last_need = 0;
static char g_xflash_io_error[192];

bool read_exact(BromIo *io, uint8_t *data, size_t length)
{
    size_t done = 0;
    size_t empty_reads = 0;
    g_read_exact_last_done = 0;
    g_read_exact_last_need = length;
    while (done < length) {
        size_t n = 0;
        if (io->read(io->context, data + done, length - done, &n) != 0) {
            g_read_exact_last_done = done;
            return false;
        }
        // USB bulk transfers can complete with zero bytes (a zero-length
        // packet) even though the request succeeded.  The Windows capture
        // contains such zero-length IN completions inside the EFEE status
        // header that follows a PGPT data block.  Zero does not mean EOF;
        // retry while the device is still streaming the message.
        if (n == 0) {
            if (++empty_reads > 1024) {
                g_read_exact_last_done = done;
                return false;
            }
            continue;
        }
        done += n;
        g_read_exact_last_done = done;
    }
    return true;
}

bool echo_bytes(BromIo *io, const uint8_t *data, size_t length)
{
    if (!write_all(io, data, length))
        return false;
    std::vector<uint8_t> reply(length);
    if (!read_exact(io, reply.data(), length))
        return false;
    return std::memcmp(reply.data(), data, length) == 0;
}

bool echo_u32(BromIo *io, uint32_t value)
{
    uint8_t bytes[4];
    put_be32(bytes, value);
    return echo_bytes(io, bytes, sizeof(bytes));
}

bool read_u16(BromIo *io, uint16_t *value)
{
    uint8_t bytes[2];
    if (!read_exact(io, bytes, sizeof(bytes)))
        return false;
    *value = get_be16(bytes);
    return true;
}

} // namespace

int BromGetHwCode(BromIo *io, uint16_t *hw_code, uint16_t *hw_version)
{
    if (!io || !io->write || !io->read)
        return -1;
    const uint8_t cmd = 0xFD;
    if (!echo_bytes(io, &cmd, 1))
        return -2;
    uint8_t reply[4];
    if (!read_exact(io, reply, sizeof(reply)))
        return -3;
    const uint32_t value = get_be32(reply);
    if (hw_code) *hw_code = (uint16_t)(value >> 16);
    if (hw_version) *hw_version = (uint16_t)(value & 0xFFFFu);
    return 0;
}

int BromGetHwSwVer(BromIo *io, uint16_t *hw_sub_code,
                   uint16_t *hw_version, uint16_t *sw_version)
{
    if (!io || !io->write || !io->read)
        return -1;
    const uint8_t cmd = 0xFC;
    if (!echo_bytes(io, &cmd, 1))
        return -2;
    uint8_t reply[8];
    if (!read_exact(io, reply, sizeof(reply)))
        return -3;
    if (hw_sub_code) *hw_sub_code = get_be16(reply + 0);
    if (hw_version) *hw_version = get_be16(reply + 2);
    if (sw_version) *sw_version = get_be16(reply + 4);
    return 0;
}

int BromRead32Words(BromIo *io, uint32_t address, uint32_t *words,
                    uint32_t dword_count)
{
    if (!io || !io->write || !io->read || !words)
        return -1;
    if (dword_count == 0)
        return 0;

    // v1 BRom_MT6276::BRom_ReadCmd32 (0x1001d970) and mtkclient
    // mtk_preloader.read(..., length=32): echo 0xD1, address and dword
    // count, read a 16-bit status, then read the words and a final status.
    const uint8_t command = 0xD1;
    if (!echo_bytes(io, &command, 1))
        return -2;
    if (!echo_u32(io, address))
        return -3;
    if (!echo_u32(io, dword_count))
        return -4;

    uint16_t status = 0;
    if (!read_u16(io, &status))
        return -5;
    if (status >= 0x1000)
        return (int)status;
    for (uint32_t i = 0; i < dword_count; ++i) {
        uint8_t bytes[4];
        if (!read_exact(io, bytes, sizeof(bytes)))
            return -6;
        words[i] = get_be32(bytes);
    }
    if (!read_u16(io, &status))
        return -7;
    if (status >= 0x1000)
        return (int)status;
    return 0;
}

int BromWrite32Words(BromIo *io, uint32_t address, const uint32_t *words,
                     uint32_t dword_count)
{
    if (!io || !io->write || !io->read)
        return -1;
    if (dword_count && !words)
        return -1;

    // v1 BRom_MT6573::BRom_WriteCmd32 (0x1001cba0, vtable slot +0x88).
    const uint8_t command = 0xD4;
    if (!echo_bytes(io, &command, 1))
        return -2;
    if (!echo_u32(io, address))
        return -3;
    if (!echo_u32(io, dword_count))
        return -4;

    uint16_t status = 0;
    if (!read_u16(io, &status))
        return -5;
    if (status >= 0x1000)
        return (int)status;
    for (uint32_t i = 0; i < dword_count; ++i) {
        if (!echo_u32(io, words[i]))
            return -6;
    }
    if (!read_u16(io, &status))
        return -7;
    if (status >= 0x1000)
        return (int)status;
    if (!read_u16(io, &status))
        return -8;
    if (status >= 0x1000)
        return (int)status;
    return 0;
}

uint16_t DaChecksum(const uint8_t *data, size_t length)
{
    uint16_t checksum = 0;
    for (size_t i = 0; i < length; i += 2) {
        const uint16_t lo = data[i];
        const uint16_t hi = (i + 1 < length) ? data[i + 1] : 0;
        checksum ^= (uint16_t)(lo | (hi << 8));
    }
    return checksum;
}

int BromSendDa(BromIo *io, uint32_t address, const uint8_t *data, size_t length,
               uint32_t sig_len, uint16_t hw_code,
               BromSlaChallengeFn sla_challenge, void *sla_usr_arg,
               BromSlaChallengeEndFn sla_end)
{
    if (!io || !io->write || !io->read || (!data && length) || sig_len > length)
        return -1;

    // prepare_data(): data (signature included when sig_len > 0) and pad to
    // an even byte count, keeping the XOR checksum over LE 16-bit words.
    std::vector<uint8_t> payload(data, data + length);
    if (payload.size() & 1)
        payload.push_back(0);
    const uint16_t checksum = DaChecksum(payload.data(), payload.size());
    const uint32_t padded_len = (uint32_t)payload.size();

    const uint8_t cmd = 0xD7;
    if (!echo_bytes(io, &cmd, 1)) return -2;
    if (!echo_u32(io, address)) return -3;
    if (!echo_u32(io, padded_len)) return -4;
    if (!echo_u32(io, sig_len)) return -5;

    uint16_t status = 0;
    if (!read_u16(io, &status)) return -6;
    if (status == 0x1D0D) {
        // mtkclient's handle_sla() BROM branch: echo SLA (0xE3), receive a
        // 32-bit status; 0x7017 means the device is already authenticated.
        if (!sla_challenge)
            return -42;
        const uint8_t sla_cmd = 0xE3;
        if (!echo_bytes(io, &sla_cmd, 1)) return -43;
        uint8_t word[4];
        if (!read_exact(io, word, 4)) return -44;
        uint32_t request_status = get_le32(word);
        if (request_status == 0x7017) {
            status = 0;
        } else {
            if (request_status > 0xFF) return -45;
            if (!read_exact(io, word, 4)) return -46;
            const uint32_t challenge_len = get_le32(word);
            // The challenge is small in practice; reject an absurd length so
            // a broken device cannot make us allocate arbitrary memory.
            if (challenge_len == 0 || challenge_len > 0x10000u) return -47;
            std::vector<uint8_t> challenge(challenge_len);
            if (!read_exact(io, challenge.data(), challenge.size())) return -48;
            unsigned char *response = nullptr;
            unsigned int response_len = 0;
            if (sla_challenge(sla_usr_arg, challenge.data(), challenge_len,
                              &response, &response_len) != 0 ||
                !response || response_len == 0 || response_len > 0xFFFFFFFFu) {
                if (sla_end && response)
                    sla_end(sla_usr_arg, response);
                return -49;
            }
            put_le32(word, response_len);
            if (!write_all(io, word, 4)) {
                if (sla_end) sla_end(sla_usr_arg, response);
                return -50;
            }
            if (!read_exact(io, word, 4)) {
                if (sla_end) sla_end(sla_usr_arg, response);
                return -51;
            }
            if (get_le32(word) != response_len) {
                if (sla_end) sla_end(sla_usr_arg, response);
                return -52;
            }
            if (!read_exact(io, word, 4)) {
                if (sla_end) sla_end(sla_usr_arg, response);
                return -53;
            }
            if (get_le32(word) > 0xFF) {
                if (sla_end) sla_end(sla_usr_arg, response);
                return -54;
            }
            const bool wrote = write_all(io, response, response_len);
            if (sla_end) sla_end(sla_usr_arg, response);
            if (!wrote) return -55;
            if (!read_exact(io, word, 4)) return -56;
            if (get_le32(word) >= 0xFF) return -57;
            status = 0;
        }
    }
    if (status > 0xFF)
        return -7;

    // upload_data(): 0x400 chunks, a zero-length packet every 0x2000 bytes,
    // plus the final ZLP (except on 0x2531), then checksum/status.
    const size_t max_chunk = 0x400;
    size_t pos = 0;
    while (pos < payload.size()) {
        const size_t chunk = (payload.size() - pos < max_chunk)
                                 ? (payload.size() - pos) : max_chunk;
        if (!write_all(io, payload.data() + pos, chunk)) return -8;
        pos += chunk;
        if ((pos % 0x2000) == 0) {
            if (!write_zlp(io)) return -9;
        }
    }
    if (hw_code != 0x2531) {
        if (!write_zlp(io)) return -10;
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
    }

    uint8_t reply[4];
    if (!read_exact(io, reply, sizeof(reply))) return -11;
    const uint16_t device_checksum = get_be16(reply + 0);
    status = get_be16(reply + 2);
    (void)checksum;
    (void)device_checksum;
    if (status > 0xFF)
        return -12;
    return 0;
}

int BromJumpDa(BromIo *io, uint32_t address)
{
    if (!io || !io->write || !io->read)
        return -1;
    const uint8_t cmd = 0xD5;
    if (!echo_bytes(io, &cmd, 1)) return -2;
    uint8_t addr_bytes[4];
    put_be32(addr_bytes, address);
    if (!write_all(io, addr_bytes, sizeof(addr_bytes))) return -3;
    uint8_t reply[4];
    if (!read_exact(io, reply, sizeof(reply))) return -4;
    if (get_be32(reply) != address) return -5;
    uint16_t status = 0;
    if (!read_u16(io, &status)) return -6;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (status != 0) return -7;
    return 0;
}

} // namespace spft

namespace spft {
namespace {

bool xflash_send(BromIo *io, const uint8_t *data, uint32_t length)
{
    uint8_t header[12];
    put_le32(header + 0, 0xFEEEEEEFu);
    put_le32(header + 4, 1); // DT_PROTOCOL_FLOW
    put_le32(header + 8, length);
    return write_all(io, header, sizeof(header)) &&
           (length == 0 || write_all(io, data, length));
}

bool xflash_send_u32(BromIo *io, uint32_t value)
{
    uint8_t body[4];
    put_le32(body, value);
    return xflash_send(io, body, sizeof(body));
}

bool xflash_read_packet(BromIo *io, std::vector<uint8_t> *payload)
{
    uint8_t header[12];
    if (!read_exact(io, header, sizeof(header))) {
        std::snprintf(g_xflash_io_error, sizeof(g_xflash_io_error),
                      "header read got %zu/%zu bytes", g_read_exact_last_done,
                      g_read_exact_last_need);
        return false;
    }
    if (get_le32(header + 0) != 0xFEEEEEEFu) {
        std::snprintf(g_xflash_io_error, sizeof(g_xflash_io_error),
                      "bad frame magic %02x%02x%02x%02x (length word %08x)",
                      header[0], header[1], header[2], header[3],
                      (unsigned)get_le32(header + 8));
        return false;
    }
    const uint32_t length = get_le32(header + 8);
    if (length > 0x40000u) {
        std::snprintf(g_xflash_io_error, sizeof(g_xflash_io_error),
                      "payload length %u exceeds 0x40000", (unsigned)length);
        return false;
    }
    payload->assign(length, 0);
    if (length != 0 && !read_exact(io, payload->data(), length)) {
        std::snprintf(g_xflash_io_error, sizeof(g_xflash_io_error),
                      "payload(%u) read got %zu/%zu bytes", (unsigned)length,
                      g_read_exact_last_done, g_read_exact_last_need);
        return false;
    }
    return true;
}

static uint32_t g_xflash_last_status = 0;

bool xflash_read_status_code(BromIo *io, uint32_t *out)
{
    std::vector<uint8_t> payload;
    if (!xflash_read_packet(io, &payload))
        return false;
    if (payload.size() == 2) {
        const uint16_t status = (uint16_t)payload[0] | ((uint16_t)payload[1] << 8);
        g_xflash_last_status = status;
        if (out) *out = status;
        return true;
    }
    if (payload.size() >= 4) {
        const uint32_t status = get_le32(payload.data());
        g_xflash_last_status = status;
        if (out) *out = (status == 0xFEEEEEEFu) ? 0 : status;
        return true;
    }
    return false;
}

bool xflash_read_status(BromIo *io)
{
    uint32_t status = 0;
    return xflash_read_status_code(io, &status) && status == 0;
}

} // namespace

uint32_t XFlashLastStatus()
{
    return g_xflash_last_status;
}

const char *XFlashLastIoError()
{
    return g_xflash_io_error;
}

int DaSyncAfterJump(BromIo *io, uint32_t log_level, uint32_t log_channel)
{
    if (!io || !io->write || !io->read)
        return -1;
    uint8_t first = 0;
    if (!read_exact(io, &first, 1))
        return -10;
    if (first != 0xC0)
        return -11;
    if (!xflash_send_u32(io, 0x434E5953u)) // SYNC_SIGNAL
        return -12;
    if (!xflash_send_u32(io, 0x010100u))   // SETUP_ENVIRONMENT
        return -13;
    uint8_t env[20];
    put_le32(env + 0, log_level);
    put_le32(env + 4, log_channel);
    put_le32(env + 8, 1);  // FtSystemOSE.OS_LINUX
    put_le32(env + 12, 0); // ufs_provision
    put_le32(env + 16, 0);
    if (!xflash_send(io, env, sizeof(env)))
        return -14;
    if (!xflash_read_status(io))
        return -15;
    if (!xflash_send_u32(io, 0x010101u))   // SETUP_HW_INIT_PARAMS
        return -16;
    uint8_t no_config[4] = {0, 0, 0, 0};
    if (!xflash_send(io, no_config, sizeof(no_config)))
        return -17;
    if (!xflash_read_status(io))
        return -18;
    std::vector<uint8_t> final_payload;
    if (!xflash_read_packet(io, &final_payload))
        return -19;
    if (final_payload.size() != 4 || get_le32(final_payload.data()) != 0x434E5953u)
        return -20;
    return 0;
}

namespace {

bool xflash_device_ctrl_query(BromIo *io, uint32_t control,
                              std::vector<uint8_t> *payload)
{
    if (!io || !io->write || !io->read)
        return false;
    if (!xflash_send_u32(io, 0x010009u)) // DEVICE_CTRL
        return false;
    if (!xflash_read_status(io))
        return false;
    if (!xflash_send_u32(io, control))
        return false;
    if (!xflash_read_status(io))
        return false;
    if (!xflash_read_packet(io, payload))
        return false;
    return xflash_read_status(io);
}

bool copy_xflash_text(const std::vector<uint8_t> &payload, char *out,
                      size_t capacity, size_t *out_len)
{
    if (out_len)
        *out_len = payload.size();
    if (!out || capacity == 0)
        return false;
    size_t n = payload.size() < capacity - 1 ? payload.size() : capacity - 1;
    if (n)
        std::memcpy(out, payload.data(), n);
    out[n] = '\0';
    return true;
}

uint64_t get_le64(const uint8_t *p)
{
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

} // namespace

int XFlashGetPacketLength(BromIo *io, uint32_t *write_length,
                          uint32_t *read_length)
{
    if (!io || !write_length || !read_length)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040007u, &payload))
        return -2;
    if (payload.size() != 8)
        return -3;
    *write_length = get_le32(payload.data());
    *read_length = get_le32(payload.data() + 4);
    return 0;
}

int XFlashGetChipId(BromIo *io, XFlashChipId *out)
{
    if (!out)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x04000Du, &payload))
        return -2;
    if (payload.size() < 10)
        return -3;
    out->hw_code = (uint16_t)(payload[0] | ((uint16_t)payload[1] << 8));
    out->hw_sub_code = (uint16_t)(payload[2] | ((uint16_t)payload[3] << 8));
    out->hw_version = (uint16_t)(payload[4] | ((uint16_t)payload[5] << 8));
    out->sw_version = (uint16_t)(payload[6] | ((uint16_t)payload[7] << 8));
    out->chip_evolution = (uint16_t)(payload[8] | ((uint16_t)payload[9] << 8));
    return 0;
}

int XFlashGetDaVersion(BromIo *io, char *out, size_t capacity, size_t *out_len)
{
    if (!out || capacity == 0)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040005u, &payload))
        return -2;
    if (payload.empty())
        return -3;
    copy_xflash_text(payload, out, capacity, out_len);
    return 0;
}

int XFlashGetConnectionAgent(BromIo *io, char *out, size_t capacity,
                             size_t *out_len)
{
    if (!out || capacity == 0)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x04000Au, &payload))
        return -2;
    if (payload.empty())
        return -3;
    copy_xflash_text(payload, out, capacity, out_len);
    return 0;
}

int XFlashGetEmmcInfo(BromIo *io, XFlashEmmcInfo *out)
{
    if (!out)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040001u, &payload))
        return -2;
    // 4+4 + eight 64-bit sizes + 16-byte CID + 8-byte firmware version.
    if (payload.size() < 96)
        return -3;
    std::memset(out, 0, sizeof(*out));
    out->type = get_le32(payload.data() + 0);
    out->block_size = get_le32(payload.data() + 4);
    out->boot1_size = get_le64(payload.data() + 8);
    out->boot2_size = get_le64(payload.data() + 16);
    out->rpmb_size = get_le64(payload.data() + 24);
    out->gp1_size = get_le64(payload.data() + 32);
    out->gp2_size = get_le64(payload.data() + 40);
    out->gp3_size = get_le64(payload.data() + 48);
    out->gp4_size = get_le64(payload.data() + 56);
    out->user_size = get_le64(payload.data() + 64);
    for (int i = 0; i < 4; ++i)
        out->cid[i] = get_le32(payload.data() + 72 + i * 4);
    out->fwver = get_le64(payload.data() + 88);
    return 0;
}

int XFlashGetUfsInfo(BromIo *io, XFlashUfsInfo *out)
{
    if (!out)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040004u, &payload))
        return -2;
    // type(4), block size(4), LU2/LU1/LU0 sizes(24), CID(16).
    if (payload.size() < 48)
        return -3;
    std::memset(out, 0, sizeof(*out));
    out->type = get_le32(payload.data() + 0);
    out->block_size = get_le32(payload.data() + 4);
    out->lu2_size = get_le64(payload.data() + 8);
    out->lu1_size = get_le64(payload.data() + 16);
    out->lu0_size = get_le64(payload.data() + 24);
    for (int i = 0; i < 4; ++i)
        out->cid[i] = get_le32(payload.data() + 32 + i * 4);
    return 0;
}

int XFlashGetNandInfo(BromIo *io, XFlashNandInfo *out)
{
    if (!out)
        return -1;
    std::memset(out, 0, sizeof(*out));
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040002u, &payload))
        return -2;
    if (payload.size() < 45)
        return -3;
    const uint8_t *p = payload.data();
    out->type = get_le32(p + 0);
    out->page_size = get_le32(p + 4);
    out->block_size = get_le32(p + 8);
    out->spare_size = get_le32(p + 12);
    out->total_size = get_le64(p + 16);
    out->available_size = get_le64(p + 24);
    out->bmt_exist = p[32];
    std::memcpy(out->nand_id, p + 33, sizeof(out->nand_id));
    return 0;
}

int XFlashGetNorInfo(BromIo *io, XFlashNorInfo *out)
{
    if (!out)
        return -1;
    std::memset(out, 0, sizeof(*out));
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040003u, &payload))
        return -2;
    if (payload.size() < 16)
        return -3;
    const uint8_t *p = payload.data();
    out->type = get_le32(p + 0);
    out->page_size = get_le32(p + 4);
    out->available_size = get_le64(p + 8);
    return 0;
}

int XFlashGetRamInfo(BromIo *io, XFlashRamInfo *out)
{
    if (!out)
        return -1;
    std::memset(out, 0, sizeof(*out));
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x04000Cu, &payload))
        return -2;
    if (payload.size() == 24) {
        const uint8_t *p = payload.data();
        out->sram_type = get_le32(p + 0);
        out->sram_base = get_le32(p + 4);
        out->sram_size = get_le32(p + 8);
        out->dram_type = get_le32(p + 12);
        out->dram_base = get_le32(p + 16);
        out->dram_size = get_le32(p + 20);
        return 0;
    }
    if (payload.size() >= 48) {
        const uint8_t *p = payload.data();
        out->sram_type = (uint32_t)get_le64(p + 0);
        out->sram_base = get_le64(p + 8);
        out->sram_size = get_le64(p + 16);
        out->dram_type = (uint32_t)get_le64(p + 24);
        out->dram_base = get_le64(p + 32);
        out->dram_size = get_le64(p + 40);
        return 0;
    }
    return -3;
}

int XFlashReadData(BromIo *io, uint32_t storage, uint32_t partition,
                   uint64_t address, uint64_t length, XFlashReadSink sink,
                   void *context)
{
    if (!io || !io->write || !io->read || !sink || length == 0)
        return -1;
    // READ_DATA (0x010005): command, parameter, then a stream of data packets.
    if (!xflash_send_u32(io, 0x010005u))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    uint8_t param[56];
    std::memset(param, 0, sizeof(param));
    put_le32(param + 0, storage);
    put_le32(param + 4, partition);
    put_le64(param + 8, address);
    put_le64(param + 16, length);
    if (!xflash_send(io, param, sizeof(param)))
        return -4;
    if (!xflash_read_status(io))   // send_param() status
        return -5;
    if (!xflash_read_status(io))   // extra status after command body
        return -6;
    uint64_t bytes_read = 0;
    while (bytes_read < length) {
        uint8_t header[12];
        if (!read_exact(io, header, sizeof(header)))
            return -7;
        if (get_le32(header + 0) != 0xFEEEEEEFu)
            return -8;
        const uint32_t packet_len = get_le32(header + 8);
        if (packet_len > 0x400000u)
            return -9;
        if (packet_len > 4) {
            if ((uint64_t)packet_len > length - bytes_read)
                return -10;
            std::vector<uint8_t> chunk(packet_len);
            if (!read_exact(io, chunk.data(), chunk.size()))
                return -11;
            if (sink(context, chunk.data(), chunk.size()) != 0)
                return -12;
            bytes_read += packet_len;
            if (!xflash_send_u32(io, 0))   // DATA_ACK, no status reply
                return -13;
        } else if (packet_len == 4) {
            uint8_t flag[4];
            if (!read_exact(io, flag, sizeof(flag)))
                return -14;
            if (get_le32(flag) != 0)
                return -15;
        } else {
            return -16;
        }
    }
    // Final status packet after the requested amount has been consumed.
    uint8_t header[12];
    if (!read_exact(io, header, sizeof(header)))
        return -17;
    if (get_le32(header + 0) != 0xFEEEEEEFu)
        return -18;
    const uint32_t final_len = get_le32(header + 8);
    if (final_len > 4)
        return -19;
    if (final_len > 0) {
        uint8_t tail[4] = {0};
        if (!read_exact(io, tail, final_len))
            return -20;
        if (final_len == 4 && get_le32(tail) != 0)
            return -21;
        if (final_len == 2 &&
            ((uint16_t)tail[0] | ((uint16_t)tail[1] << 8)) != 0)
            return -22;
    }
    return 0;
}

namespace {

// DEVICE_CTRL with no parameter.  mtkclient calls this after a successful
// writeflash() with CC_OPTIONAL_DOWNLOAD_ACT (0x800005).
bool xflash_device_ctrl_no_param(BromIo *io, uint32_t control)
{
    if (!io || !io->write || !io->read)
        return false;
    if (!xflash_send_u32(io, 0x010009u)) // DEVICE_CTRL
        return false;
    if (!xflash_read_status(io))
        return false;
    if (!xflash_send_u32(io, control))
        return false;
    if (!xflash_read_status(io))
        return false;
    std::vector<uint8_t> payload;
    if (!xflash_read_packet(io, &payload))
        return false;
    return xflash_read_status(io);
}

} // namespace

int XFlashWriteData(BromIo *io, uint32_t storage, uint32_t partition,
                    uint64_t address, const uint8_t *data, uint64_t length,
                    XFlashWriteProgress progress, void *progress_context,
                    uint32_t max_chunk)
{
    if (!io || !io->write || !io->read || !data || length == 0 ||
        (length % 512) != 0)
        return -1;
    // WRITE_DATA (0x010004): command, parameter, then repeated chunks of
    // [4-byte zero][4-byte checksum][padded data], each followed by status.
    if (!xflash_send_u32(io, 0x010004u))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    uint8_t param[56];
    std::memset(param, 0, sizeof(param));
    put_le32(param + 0, storage);
    put_le32(param + 4, partition);
    put_le64(param + 8, address);
    put_le64(param + 16, length);
    if (!xflash_send(io, param, sizeof(param)))
        return -4;
    if (!xflash_read_status(io))
        return -5;
    // Use the DA-negotiated packet size when available (mtkclient's
    // writeflash() does the same via GET_PACKET_LENGTH).  Fall back to the
    // conservative 64 KiB value used before packet-length negotiation.
    uint32_t chunk_limit = max_chunk;
    if (chunk_limit < 512 || (chunk_limit % 512) != 0)
        chunk_limit = 0x10000u;
    uint64_t offset = 0;
    while (offset < length) {
        uint64_t remaining = length - offset;
        uint32_t chunk = remaining > chunk_limit ? chunk_limit
                                                 : (uint32_t)remaining;
        uint32_t checksum = 0;
        for (uint32_t i = 0; i < chunk; ++i)
            checksum = (checksum + data[offset + i]) & 0xFFFFu;
        if (!xflash_send_u32(io, 0))
            return -6;
        if (!xflash_send_u32(io, checksum))
            return -7;
        if (!xflash_send(io, data + offset, chunk))
            return -8;
        if (!xflash_read_status(io))
            return -9;
        offset += chunk;
        if (progress)
            progress(progress_context, offset);
    }
    if (!xflash_read_status(io)) // final status after all data chunks
        return -10;
    // mtkclient's writeflash() performs this final DEVICE_CTRL after a
    // successful write.  It is ignored on failure there as well.
    (void)xflash_device_ctrl_no_param(io, 0x800005u); // CC_OPTIONAL_DOWNLOAD_ACT
    return 0;
}

static int xflash_send_image_data(BromIo *io, const uint8_t *data,
                                  uint64_t length, uint32_t packet_size,
                                  XFlashWriteProgress progress,
                                  void *progress_context)
{
    uint64_t offset = 0;
    while (offset < length) {
        const uint64_t remaining = length - offset;
        const uint32_t chunk = remaining > packet_size
            ? packet_size : (uint32_t)remaining;
        const uint8_t ack = 0x5A;
        if (!write_all(io, &ack, 1))
            return -14;
        if (!write_all(io, data + offset, chunk))
            return -15;
        uint16_t checksum = 0;
        for (uint32_t i = 0; i < chunk; ++i)
            checksum = (uint16_t)(checksum + data[offset + i]);
        uint8_t ck[2];
        put_be16(ck, checksum);
        if (!write_all(io, ck, sizeof(ck)))
            return -16;
        uint8_t response = 0;
        if (!read_exact(io, &response, 1))
            return -17;
        if (response == 0xA5) {
            uint8_t b4[4];
            if (read_exact(io, b4, sizeof(b4)))
                g_xflash_last_status = get_be32(b4);
            return -18;
        }
        if (response != 0x69) // DA "continue" ack
            return -19;
        offset += chunk;
        if (progress)
            progress(progress_context, offset);
    }
    return 0;
}

int XFlashWriteImage61(BromIo *io, uint32_t partition, uint64_t address,
                       const uint8_t *data, uint64_t length,
                       uint32_t image_index, uint32_t image_flags,
                       XFlashWriteProgress progress, void *progress_context,
                       bool send_phone_info)
{
    if (!io || !io->write || !io->read || !data || length == 0 ||
        length > 0xFFFFFFFFu)
        return -1;
    // This is the older DA "SDMMC_WRITE_IMAGE" protocol used by 5.2404's
    // CMD_SDMMC_WriteImage (FUN_10050180).  It is a raw byte protocol, not
    // an XFlash flow packet, and is deliberately separate from
    // XFlashWriteData above.
    const uint8_t cmd = 0x61;
    if (!write_all(io, &cmd, 1))
        return -2;

    // DA_cmd::SendPhoneInfo(): two big-endian 64-bit values (system time and
    // MAC address).  5.2404's CMD_SDMMC_WriteImage only sends them when the
    // connection flag at +0x30 is nonzero; the 5.2404 code sets that flag
    // only for MT6592.  Sending it to an MT6765 desynchronizes the 0x61
    // stream (the DA would treat the first time byte as the checksum level).
    uint64_t host_time = 0;
    uint8_t value64[8];
    if (send_phone_info) {
        host_time = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        for (int i = 0; i < 8; ++i)
            value64[i] = (uint8_t)(host_time >> (56 - i * 8));
        if (!write_all(io, value64, sizeof(value64)))
            return -3;
        std::memset(value64, 0, sizeof(value64));
        if (!write_all(io, value64, sizeof(value64)))
            return -3;
    }

    uint8_t one = 0; // checksum level sent by the scatter path
    if (!write_all(io, &one, 1))
        return -4;
    one = (uint8_t)partition;
    if (!write_all(io, &one, 1))
        return -5;
    for (int i = 0; i < 8; ++i)
        value64[i] = (uint8_t)(address >> (56 - i * 8));
    if (!write_all(io, value64, sizeof(value64)))
        return -6;
    for (int i = 0; i < 8; ++i)
        value64[i] = (uint8_t)(length >> (56 - i * 8));
    if (!write_all(io, value64, sizeof(value64)))
        return -7;
    one = (uint8_t)image_index;
    if (!write_all(io, &one, 1))
        return -8;
    one = (uint8_t)image_flags;
    if (!write_all(io, &one, 1))
        return -9;

    uint8_t b4[4];
    if (!read_exact(io, b4, sizeof(b4)))
        return -10;
    const uint32_t packet_size = get_be32(b4);
    if (packet_size == 0)
        return -11;
    uint8_t response = 0;
    if (!read_exact(io, &response, 1))
        return -12;
    if (response != 0x5A) {
        if (response == 0xA5 && read_exact(io, b4, sizeof(b4))) {
            g_xflash_last_status = get_be32(b4);
        }
        return -13;
    }

    // 10053b00 sends 0x5A + chunk + BE16 checksum per chunk, waits for
    // 'i' (0x69), and returns as soon as the chunk loop ends.  There is
    // no extra whole-image checksum after the loop.
    return xflash_send_image_data(io, data, length, packet_size, progress,
                                  progress_context);
}

int XFlashCheckSecInfo(BromIo *io)
{
    // 5.2404 FlashToolLib v1 的 CMD_CheckSecInfo (0xE0) 在 0x51 前被调用。
    // 我们当前没有 SEC_INFO 内容（scatter/DA report 的 flag 为 0），因此发送
    // 长度为 0 的 SEC_INFO，等 DA 的 1 字节应答后再进入 0x51。
    if (!io || !io->write || !io->read)
        return -1;
    const uint8_t cmd = 0xE0;
    if (!write_all(io, &cmd, 1))
        return -2;
    const uint8_t zero[4] = {0, 0, 0, 0};
    if (!write_all(io, zero, sizeof(zero)))
        return -3;
    uint8_t reply = 0;
    if (!read_exact(io, &reply, 1))
        return -4;
    return 0;
}

int XFlashDownloadBootloader(BromIo *io, uint32_t storage_type,
                             const uint8_t key_hash[32],
                             const XFlashBootloaderImage *images,
                             size_t image_count,
                             XFlashWriteProgress progress,
                             void *progress_context,
                             bool send_phone_info)
{
    if (!io || !io->write || !io->read || !images || image_count == 0 ||
        image_count > 0xFFFFFFFFu)
        return -1;
    uint8_t device_type = 0;
    uint32_t packet_size = 0x400;
    if (storage_type == 2) {          // HW_STORAGE_EMMC
        device_type = 5;
        packet_size = 0x2000;
    } else if (storage_type == 3) {   // HW_STORAGE_SDMMC
        device_type = 8;
        packet_size = 0x2000;
    } else {
        return -1;
    }

    uint8_t b[8];
    const uint8_t cmd = 0x51;
    if (!write_all(io, &cmd, 1))
        return -2;
    uint8_t response = 0;
    if (!read_exact(io, &response, 1))
        return -3;
    if (response != 'Z') {
        if (read_exact(io, b, 4))
            g_xflash_last_status = get_be32(b);
        return -4;
    }
    // DA_cmd::SendPhoneInfo is a no-op for MT6765 (conn+0x30 is zero).
    if (send_phone_info) {
        uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        for (int i = 0; i < 8; ++i)
            b[i] = (uint8_t)(now >> (56 - i * 8));
        if (!write_all(io, b, 8))
            return -5;
        std::memset(b, 0, 8);
        if (!write_all(io, b, 8))
            return -5;
    }
    // KEY hash length is BE32 0x20, followed by the 32-byte value.
    put_be32(b, 0x20);
    if (!write_all(io, b, 4))
        return -6;
    if (key_hash) {
        if (!write_all(io, key_hash, 32))
            return -6;
    } else {
        uint8_t zero_hash[32] = {};
        if (!write_all(io, zero_hash, sizeof(zero_hash)))
            return -6;
    }
    if (!read_exact(io, b, 4))
        return -7;
    uint32_t hash_result = get_be32(b);
    if (hash_result != 0) {
        g_xflash_last_status = hash_result;
        return -8;
    }
    put_be32(b, packet_size);
    if (!write_all(io, b, 4))
        return -9;
    if (!write_all(io, &device_type, 1))
        return -10;
    if (!read_exact(io, &response, 1))
        return -11;
    if (response != 'Z') {
        if (read_exact(io, b, 4))
            g_xflash_last_status = get_be32(b);
        return -12;
    }
    // "check Header Block": 'Z' = first download, 'i' = updating.
    if (!read_exact(io, &response, 1))
        return -13;
    if (response != 'Z' && response != 'i') {
        if (read_exact(io, b, 4))
            g_xflash_last_status = get_be32(b);
        return -14;
    }
    put_be32(b, (uint32_t)image_count);
    if (!write_all(io, b, 4))
        return -15;
    std::this_thread::sleep_for(std::chrono::seconds(1));

    for (size_t i = 0; i < image_count; ++i) {
        const XFlashBootloaderImage &im = images[i];
        if (!im.enabled) {
            const uint8_t no = 0xA5;
            if (!write_all(io, &no, 1))
                return -16;
            continue;
        }
        const uint8_t yes = 0x5A;
        if (!write_all(io, &yes, 1))
            return -17;
        if (!write_all(io, &device_type, 1))
            return -18;
        put_be16(b, 0);             // BL_TYPE (rom+0x80)
        if (!write_all(io, b, 2))
            return -19;
        for (int j = 0; j < 8; ++j)
            b[j] = (uint8_t)(im.address >> (56 - j * 8));
        if (!write_all(io, b, 8))
            return -20;
        put_be32(b, im.boundary_addr);
        if (!write_all(io, b, 4))
            return -21;
        put_be32(b, im.attribute);
        if (!write_all(io, b, 4))
            return -22;
        put_be32(b, im.max_size);
        if (!write_all(io, b, 4))
            return -23;
        if (!write_all(io, &im.ac_enable, 1))
            return -24;
        put_be32(b, im.ac_final_offset);
        if (!write_all(io, b, 4))
            return -25;
        put_be32(b, im.ac_length);
        if (!write_all(io, b, 4))
            return -26;
        put_be32(b, im.bl_size);
        if (!write_all(io, b, 4))
            return -27;
        const uint8_t zero = 0;
        if (!write_all(io, &zero, 1) || !write_all(io, &zero, 1))
            return -28;
        if (!read_exact(io, &response, 1))
            return -29;
        if (response != 'Z') {
            if (read_exact(io, b, 4))
                g_xflash_last_status = get_be32(b);
            return -30;
        }
    }
    // Set BL Profiles - one final ACK.
    if (!read_exact(io, &response, 1))
        return -31;
    if (response != 'Z') {
        if (read_exact(io, b, 4))
            g_xflash_last_status = get_be32(b);
        return -32;
    }
    uint64_t done = 0;
    for (size_t i = 0; i < image_count; ++i) {
        const XFlashBootloaderImage &im = images[i];
        if (!im.enabled || !im.data || im.data_length == 0)
            continue;
        int rc = xflash_send_image_data(io, im.data, im.data_length,
                                        packet_size, nullptr, nullptr);
        if (rc != 0)
            return rc;
        done += im.data_length;
        (void)progress;
        (void)progress_context;
    }
    // "wait for post-process of download bootloader": 5 second read.
    if (!read_exact(io, &response, 1))
        return -33;
    if (response != 'Z') {
        if (read_exact(io, b, 4))
            g_xflash_last_status = get_be32(b);
        return -34;
    }
    (void)done;
    return 0;
}

int XFlashFormat(BromIo *io, uint32_t storage, uint32_t partition,
                 uint64_t address, uint64_t length, uint32_t erase_flag)
{
    if (!io || !io->write || !io->read)
        return -1;
    // FORMAT (0x010003), matching mtkclient formatflash(): command, status,
    // 56-byte parameter, then a continuation handshake followed by
    // STATUS_COMPLETE. (FORMAT_PARTITION 0x010006 is a different, name-based
    // command that needs a partition table and StartDlInfo/EndDlInfo.)
    if (!xflash_send_u32(io, 0x010003u))
        return -2;
    uint32_t status = 0;
    if (!xflash_read_status_code(io, &status) || status != 0)
        return -3;
    uint8_t param[56];
    std::memset(param, 0, sizeof(param));
    put_le32(param + 0, storage);
    put_le32(param + 4, partition);
    put_le64(param + 8, address);
    put_le64(param + 16, length);
    // The final eight u32 values are the NandExtension fields.  The fifth
    // one (offset 40) is format_level: 0 = normal erase, 1 = force erase,
    // 2 = mark as bad block (matches NUTL_EraseFlag_E).
    put_le32(param + 40, erase_flag);
    if (!xflash_send(io, param, sizeof(param)))
        return -4;
    // 5.2404 USB capture: after the 56-byte parameter the DA first returns a
    // zero status, then STATUS_CONTINUE and a percentage.
    if (!xflash_read_status(io))
        return -4;
    if (!xflash_read_status_code(io, &status))
        return -5;
    unsigned int spins = 0;
    while (status == 0x40040004u) { // STATUS_CONTINUE
        uint32_t percent = 0;
        if (!xflash_read_status_code(io, &percent))
            return -6;
        // `percent` is progress (the capture contains 100 after 1.4 s of
        // formatting).  It is not a millisecond timeout.
        if (!xflash_send_u32(io, 0)) // ack
            return -7;
        if (!xflash_read_status_code(io, &status))
            return -8;
        if (++spins > 100000)
            return -9;
    }
    if (status != 0x40040005u && status != 0) // STATUS_COMPLETE
        return -10;
    return 0;
}

int XFlashDeviceCtrlQueryNoParam(BromIo *io, uint32_t control)
{
    if (!io || !io->write || !io->read)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, control, &payload))
        return -2;
    return 0;
}

int XFlashPostBootCtrl(BromIo *io)
{
    if (!io || !io->write || !io->read)
        return -1;
    // 5.2404 capture, first transaction after stage-2 DA boot:
    // 0x010009 DEVICE_CTRL 0x02000C, then a zero-length parameter packet.
    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -2;
    if (!xflash_send_u32(io, 0x02000Cu) || !xflash_read_status(io))
        return -3;
    if (!xflash_send(io, nullptr, 0))
        return -4;
    if (!xflash_read_status(io))
        return -5;
    return 0;
}

int XFlashDeviceCtrlNoPayload(BromIo *io, uint32_t control)
{
    if (!io || !io->write || !io->read)
        return -1;
    // Used by the captured 0x080007 control immediately before PGPT:
    // after the control status the DA sends one more empty status packet
    // and no payload packet.
    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -2;
    if (!xflash_send_u32(io, control) || !xflash_read_status(io))
        return -3;
    if (!xflash_read_status(io))
        return -4;
    return 0;
}

int XFlashFormatBegin(BromIo *io)
{
    if (!io || !io->write || !io->read)
        return -1;
    // 5.2404 capture: DEVICE_CTRL 0x020005 yields one status-like flow
    // packet carrying 0xC0010004 (Windows ignores it and proceeds).
    if (!xflash_send_u32(io, 0x010009u))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    if (!xflash_send_u32(io, 0x020005u))
        return -4;
    uint32_t code = 0;
    if (!xflash_read_status_code(io, &code))
        return -5;
    if (code != 0 && code != 0xC0010004u)
        return -6;
    // StartDlInfo (0x080001): the capture has two zero status packets.
    if (!xflash_send_u32(io, 0x010009u))
        return -7;
    if (!xflash_read_status(io))
        return -8;
    if (!xflash_send_u32(io, 0x080001u))
        return -9;
    if (!xflash_read_status(io))
        return -10;
    if (!xflash_read_status(io))
        return -11;
    return 0;
}

int XFlashReadPartitionTable(BromIo *io, const char *partition_name,
                             std::vector<uint8_t> *out_data)
{
    if (!io || !io->write || !io->read || !partition_name ||
        std::strlen(partition_name) != 4 || !out_data)
        return -1;
    // 0x010002 READ_PMT: command/status, 4-byte name/status, an 8-byte
    // little-endian data length/status, the data packet, then a host zero
    // ACK and a final status.  The 5.2404 capture sends the name directly
    // after the first status (there is no zero between name and length).
    if (!xflash_send_u32(io, 0x010002u))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    if (!xflash_send(io, reinterpret_cast<const uint8_t *>(partition_name), 4))
        return -4;
    if (!xflash_read_status(io))
        return -5;
    std::vector<uint8_t> length_payload;
    if (!xflash_read_packet(io, &length_payload))
        return -6;
    if (length_payload.size() != 8)
        return -7;
    const uint64_t length = get_le64(length_payload.data());
    if (length == 0 || length > 0x40000u)
        return -8;
    if (!xflash_read_status(io))
        return -9;
    std::vector<uint8_t> data;
    if (!xflash_read_packet(io, &data))
        return -10;
    if (data.size() != length)
        return -11;
    if (!xflash_send_u32(io, 0))
        return -12;
    if (!xflash_read_status(io))
        return -13;
    out_data->swap(data);
    return 0;
}

int XFlashDownloadImage(BromIo *io, const char *partition_name,
                        const uint8_t *data, uint64_t length,
                        XFlashWriteProgress progress, void *progress_context,
                        uint32_t max_chunk)
{
    if (!io || !io->write || !io->read || !partition_name ||
        !partition_name[0] || !data || length == 0 ||
        std::strlen(partition_name) > 0xffffffffu)
        return -1;

    // SP Flash Tool 5.2404 FlashtoollibEx asks for the preferred packet
    // length before every image.  On the H506 MT6765 capture this returns
    // 2 MiB for both directions.
    uint32_t write_length = 0, read_length = 0;
    if (XFlashGetPacketLength(io, &write_length, &read_length) != 0)
        return -2;
    if (write_length == 0 || write_length > 0x1000000u)
        write_length = 0x200000u;
    if (max_chunk != 0 && max_chunk < write_length)
        write_length = max_chunk;
    if (write_length < 512)
        return -2;

    if (!xflash_send_u32(io, 0x010001u)) // Cmd.DOWNLOAD
        return -3;
    if (!xflash_read_status(io))
        return -4;

    const uint32_t name_length = (uint32_t)std::strlen(partition_name);
    if (!xflash_send(io, reinterpret_cast<const uint8_t *>(partition_name),
                     name_length))
        return -5;
    uint8_t size_le[8];
    put_le64(size_le, length);
    if (!xflash_send(io, size_le, sizeof(size_le)))
        return -6;
    if (!xflash_read_status(io))
        return -7;

    uint64_t done = 0;
    while (done < length) {
        const uint32_t chunk =
            (uint32_t)std::min<uint64_t>(write_length, length - done);
        uint32_t sum = 0;
        for (uint32_t i = 0; i < chunk; ++i)
            sum += data[done + i];
        // The 5.2404 capture contains 0x00006a94 for a preloader whose
        // 32-bit byte sum is 0x01556a94: the wire checksum is the low
        // 16 bits, zero-extended to a u32.
        sum &= 0xffffu;
        uint8_t zero[4] = {0, 0, 0, 0};
        uint8_t sum_le[4];
        put_le32(sum_le, sum);
        // Windows packet sequence: zero u32, checksum u32, data packet,
        // then one status for the whole group.
        if (!xflash_send(io, zero, sizeof(zero)))
            return -8;
        if (!xflash_send(io, sum_le, sizeof(sum_le)))
            return -9;
        if (!xflash_send(io, data + done, chunk))
            return -10;
        if (!xflash_read_status(io))
            return -11;
        done += chunk;
        if (progress)
            progress(progress_context, done);
    }
    // Every chunk has one completion status; after the final chunk the
    // 5.2404 capture shows one additional all-zero status completing the
    // image operation (two IN packets in a row before the next command).
    if (!xflash_read_status(io))
        return -12;
    return 0;
}

int XFlashFormatPartition(BromIo *io, const char *partition_name)
{
    if (!io || !io->write || !io->read || !partition_name || !*partition_name)
        return -1;
    const size_t name_length = std::strlen(partition_name);
    if (name_length > 0xFFFFFFFFu)
        return -2;

    // Sequence taken from penumbra's XFlash format_partition():
    // DEVICE_CTRL, StartDlInfo (+ an extra status), FORMAT_PARTITION,
    // raw flow-framed partition name, progress loop, then DEVICE_CTRL and
    // EndDlInfo (+ an extra status).  xflash_send() does not consume a
    // status itself, so each packet below is followed by its own read.
    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -3; // DEVICE_CTRL
    if (!xflash_send_u32(io, 0x080001u) || !xflash_read_status(io) ||
        !xflash_read_status(io))
        return -4; // StartDlInfo
    if (!xflash_send_u32(io, 0x010006u) || !xflash_read_status(io))
        return -5; // FORMAT_PARTITION
    if (!xflash_send(io, reinterpret_cast<const uint8_t *>(partition_name),
                     (uint32_t)name_length))
        return -6;

    // PROGRESS_TICK (0x40040004) carries the percentage in a second
    // flow packet; acknowledge it without waiting for a status.  The final
    // PROGRESS_COMPLETE packet closes the erase operation.
    bool complete = false;
    for (unsigned int spins = 0; spins < 100000; ++spins) {
        uint32_t status = 0;
        if (!xflash_read_status_code(io, &status))
            return -7;
        if (status == 0x40040005u) { // PROGRESS_COMPLETE
            complete = true;
            break;
        }
        if (status != 0x40040004u) // PROGRESS_TICK
            return -8;
        uint32_t percent = 0;
        if (!xflash_read_status_code(io, &percent))
            return -9;
        if (!xflash_send_u32(io, 0)) // progress ack
            return -10;
    }
    if (!complete)
        return -11;

    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -12; // DEVICE_CTRL
    if (!xflash_send_u32(io, 0x080002u) || !xflash_read_status(io) ||
        !xflash_read_status(io))
        return -13; // EndDlInfo
    return 0;
}

namespace {

// DEVICE_CTRL with a single u32 parameter: command/status, control/status,
// parameter packet/status.  This mirrors mtkclient's send_devctrl(param).
bool xflash_device_ctrl_u32(BromIo *io, uint32_t control, uint32_t value)
{
    if (!io || !io->write || !io->read)
        return false;
    if (!xflash_send_u32(io, 0x010009u)) // DEVICE_CTRL
        return false;
    if (!xflash_read_status(io))
        return false;
    if (!xflash_send_u32(io, control))
        return false;
    if (!xflash_read_status(io))
        return false;
    if (!xflash_send_u32(io, value))
        return false;
    return xflash_read_status(io);
}

} // namespace

int XFlashSetResetKey(BromIo *io, uint32_t reset_key)
{
    return xflash_device_ctrl_u32(io, 0x020004u, reset_key) ? 0 : -2;
}

int XFlashSetChecksumLevel(BromIo *io, uint32_t level)
{
    return xflash_device_ctrl_u32(io, 0x020003u, level) ? 0 : -2;
}

int XFlashShutdown(BromIo *io, uint32_t mode)
{
    if (!io || !io->write || !io->read)
        return -1;
    if (!xflash_send_u32(io, 0x010007u)) // SHUTDOWN
        return -2;
    if (!xflash_read_status(io))
        return -3;
    uint32_t fields[8] = {mode == 0 ? 0u : 1u, 0, 0, mode, 0, 0, 0, 0};
    uint8_t payload[32];
    for (size_t i = 0; i < 8; ++i)
        put_le32(payload + i * 4, fields[i]);
    if (!xflash_send(io, payload, sizeof(payload)))
        return -4;
    if (!xflash_read_status(io))
        return -5;
    return 0;
}

// Exact 5.2404 FlashtoollibEx tail after the last DOWNLOAD image:
//   DEVICE_CTRL, END operation with two statuses, SHUTDOWN, 28 zero bytes.
// The Windows capture does not use the older XFlashShutdown 32-byte layout.
// Omitting this tail leaves the phone sitting in preloader after a successful
// image download, so the next boot never starts even though the flash
// contents may be complete.
int XFlashFinishDownload(BromIo *io)
{
    if (!io || !io->write || !io->read)
        return -1;
    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -2; // DEVICE_CTRL
    if (!xflash_send_u32(io, 0x080005u) || !xflash_read_status(io) ||
        !xflash_read_status(io))
        return -3; // end-of-operation control, two status packets
    if (!xflash_send_u32(io, 0x010007u) || !xflash_read_status(io))
        return -4; // SHUTDOWN
    uint8_t params[28] = {0};
    if (!xflash_send(io, params, sizeof(params)))
        return -5;
    if (!xflash_read_status(io))
        return -6;
    return 0;
}

int XFlashInitExtRam(BromIo *io, const uint8_t *emi, size_t length)
{
    if (!io || !io->write || !io->read || !emi || length == 0 ||
        length > 0xFFFFFFFFu)
        return -1;
    // mtkclient's send_emi(): INIT_EXT_RAM, status, one u32 length packet,
    // one EMI payload packet, then its status.
    if (!xflash_send_u32(io, 0x01000Au))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    if (!xflash_send_u32(io, (uint32_t)length))
        return -4;
    if (!xflash_send(io, emi, (uint32_t)length))
        return -5;
    if (!xflash_read_status(io))
        return -6;
    return 0;
}

int XFlashBootTo(BromIo *io, uint64_t address, const uint8_t *data,
                 uint64_t length)
{
    if (!io || !io->write || !io->read || !data || length == 0 ||
        length > 0xFFFFFFFFu)
        return -1;
    // BOOT_TO (0x010008): command/status, <u64 addr, u64 length> packet,
    // payload packet/status, then wait for the booted stage to answer
    // (0x434E5953 sync signal or 0).
    if (!xflash_send_u32(io, 0x010008u))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    uint8_t param[16];
    put_le64(param + 0, address);
    put_le64(param + 8, length);
    if (!xflash_send(io, param, sizeof(param)))
        return -4;
    if (!xflash_send(io, data, (uint32_t)length))
        return -5;
    if (!xflash_read_status(io))
        return -6;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    uint32_t status = 0;
    if (!xflash_read_status_code(io, &status))
        return -7;
    if (status != 0 && status != 0x434E5953u)
        return -8;
    return 0;
}

int XFlashGetSlaEnabledStatus(BromIo *io, uint32_t *enabled)
{
    if (!enabled)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040016u, &payload))
        return -2;
    if (payload.size() < 4)
        return -3;
    *enabled = get_le32(payload.data());
    return 0;
}

int XFlashGetDevFwInfo(BromIo *io, uint8_t challenge[16])
{
    if (!challenge)
        return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040013u, &payload))
        return -2;
    if (payload.size() < 20)
        return -3;
    std::memcpy(challenge, payload.data() + 4, 16);
    return 0;
}

int XFlashSwitchUsbSpeed(BromIo *io)
{
    if (!io || !io->write || !io->read)
        return -1;
    if (!xflash_send_u32(io, 0x01000Bu) || !xflash_read_status(io))
        return -2;
    uint8_t magic[4];
    put_le32(magic, 0x0E8D2001u);
    if (!xflash_send(io, magic, sizeof(magic)) || !xflash_read_status(io))
        return -3;
    return 0;
}

int XFlashSetRemoteSecPolicy(BromIo *io, const uint8_t *signature,
                             size_t length)
{
    if (!io || !io->write || !io->read || !signature || length == 0 ||
        length > 0xFFFFFFFFu)
        return -1;
    // DEVICE_CTRL command + control, then a parameter flow packet carrying
    // the signature, followed by one final status (mtkclient send_devctrl).
    if (!xflash_send_u32(io, 0x010009u) || !xflash_read_status(io))
        return -2;
    if (!xflash_send_u32(io, 0x02000Bu) || !xflash_read_status(io))
        return -3;
    if (!xflash_send(io, signature, (uint32_t)length))
        return -4;
    if (!xflash_read_status(io))
        return -5;
    return 0;
}

namespace {

bool memtest_write_u32(BromIo *io, uint32_t value)
{
    uint8_t bytes[4];
    put_be32(bytes, value);
    return write_all(io, bytes, sizeof(bytes));
}

bool memtest_read_u32(BromIo *io, uint32_t *value)
{
    uint8_t bytes[4];
    if (!value || !read_exact(io, bytes, sizeof(bytes)))
        return false;
    *value = get_be32(bytes);
    return true;
}

bool memtest_write_u64(BromIo *io, uint64_t value)
{
    uint8_t bytes[8];
    put_be32(bytes, (uint32_t)(value >> 32));
    put_be32(bytes + 4, (uint32_t)value);
    return write_all(io, bytes, sizeof(bytes));
}

bool memtest_read_u64(BromIo *io, uint64_t *value)
{
    uint8_t bytes[8];
    if (!value || !read_exact(io, bytes, sizeof(bytes)))
        return false;
    *value = ((uint64_t)get_be32(bytes) << 32) | get_be32(bytes + 4);
    return true;
}

} // namespace

int XFlashMemoryTest(BromIo *io, uint32_t memory_device, uint64_t start_addr,
                     uint64_t size, uint32_t memory_io, uint32_t test_method,
                     uint32_t test_pattern, uint8_t *dump_buf,
                     const XFlashMemoryTestCallbacks *callbacks,
                     XFlashMemoryTestResult *result, int *stop_flag)
{
    if (!io || !io->write || !io->read || !result)
        return -1;
    if (test_method == 0 && size > 0 && !dump_buf)
        return -2;

    std::memset(result, 0, sizeof(*result));
    if (stop_flag)
        *stop_flag = 0;
    if (callbacks && callbacks->init)
        callbacks->init(callbacks->init_context);

    const uint8_t command = 0xFE;
    if (!write_all(io, &command, 1))
        return -3;
    if (!memtest_write_u32(io, memory_device))
        return -4;
    if (!memtest_write_u64(io, start_addr))
        return -5;
    if (!memtest_write_u64(io, size))
        return -6;
    if (!memtest_write_u32(io, memory_io))
        return -7;
    if (!memtest_write_u32(io, test_method))
        return -8;
    if (!memtest_write_u32(io, test_pattern))
        return -9;

    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1))
        return -10;
    if (ack != 0x5A) {
        uint32_t status = 0;
        if (!memtest_read_u32(io, &status))
            return -11;
        result->ret = status;
        return 0;
    }

    if (test_method == 0) {
        uint32_t packet_length = 0;
        if (size == 0)
            goto read_final_status;
        if (!memtest_read_u32(io, &packet_length))
            return -12;

        uint64_t done = 0;
        unsigned int checksum_failures = 0;
        while (done < size) {
            const uint64_t remaining = size - done;
            const uint32_t want = remaining < packet_length
                                      ? (uint32_t)remaining
                                      : packet_length;
            if (want == 0)
                return -13;
            std::vector<uint8_t> packet((size_t)want + 2);
            if (!read_exact(io, packet.data(), packet.size()))
                return -14;

            uint16_t sum = 0;
            for (uint32_t i = 0; i < want; ++i)
                sum = (uint16_t)(sum + packet[i]);
            if (sum != get_be16(packet.data() + want)) {
                if (++checksum_failures >= 3)
                    return -15;
                const uint8_t nack = 0xA5;
                if (!write_all(io, &nack, 1))
                    return -16;
                continue;
            }
            checksum_failures = 0;
            std::memcpy(dump_buf + done, packet.data(), want);
            done += want;
            if (callbacks && callbacks->progress)
                callbacks->progress((uint32_t)done, 0, 0,
                                    callbacks->progress_context);
            const uint8_t ok = 0x5A;
            if (!write_all(io, &ok, 1))
                return -17;
        }
    }

read_final_status:
    uint32_t status = 0;
    if (!memtest_read_u32(io, &status))
        return -18;
    result->ret = status;
    while (status == 0xBD1u || status == 0xBE5u) {
        uint32_t value = 0;
        if (!memtest_read_u32(io, &value))
            return -19;
        if (callbacks && callbacks->progress)
            callbacks->progress(value, 0, 0, callbacks->progress_context);
        if (status == 0xBE5u) {
            ++result->num_bad_blocks;
            if (callbacks && callbacks->bad_block)
                callbacks->bad_block(value, callbacks->bad_block_context);
        }
        if (stop_flag && *stop_flag == 9876) {
            const uint8_t cancel = 0x96;
            if (!write_all(io, &cancel, 1))
                return -20;
            result->ret = 1000;
            return 0;
        }
        const uint8_t ok = 0x5A;
        if (!write_all(io, &ok, 1))
            return -21;
        if (!memtest_read_u32(io, &status))
            return -22;
        result->ret = status;
    }

    if (status == 0)
        return 0;

    uint64_t fail_addr = 0;
    uint32_t value = 0;
    if (!memtest_read_u64(io, &fail_addr))
        return -23;
    result->fail_addr = fail_addr;
    if (!memtest_read_u32(io, &value))
        return -24;
    result->fail_pattern = value;
    if (!memtest_read_u32(io, &value))
        return -25;
    result->pass_pattern = value;
    if (!memtest_read_u32(io, &value))
        return -26;
    result->fail_value = value;
    if (!memtest_read_u32(io, &value))
        return -27;
    result->fail_pin = value;
    if (!memtest_read_u32(io, &value))
        return -28;
    result->fail_pin2 = value;
    return 0;
}

int XFlashCheckBattery(BromIo *io, uint32_t *voltage_mv) {
    if (!io || !io->write || !io->read || !voltage_mv) return -1;
    *voltage_mv = 0;

    const uint8_t command = 0xD0;  // DA_GET_BATTERY_VOLTAGE_CMD
    if (!write_all(io, &command, 1)) return -3;

    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -4;
    if (ack != 0x5A) return -5;

    uint8_t bytes[4] = {0};
    if (!read_exact(io, bytes, sizeof(bytes))) return -6;
    *voltage_mv = get_be32(bytes);
    return 0;
}

int XFlashEnableWatchdog(BromIo *io, uint32_t timeout_ms, uint32_t flags) {
    if (!io || !io->write || !io->read)
        return -1;
    const uint8_t command = 0xDB;
    if (!write_all(io, &command, 1))
        return -2;
    // ROUND(timeout_ms / 15.6), sent as a 16-bit big-endian value.
    const uint32_t ticks = ((timeout_ms & 0xFFFFu) * 10u + 78u) / 156u;
    uint8_t timeout[2];
    put_be16(timeout, (uint16_t)ticks);
    if (!write_all(io, timeout, sizeof(timeout)))
        return -3;
    uint8_t flag_bytes[4];
    put_be32(flag_bytes, flags);
    if (!write_all(io, flag_bytes, sizeof(flag_bytes)))
        return -4;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1))
        return -5;
    if (ack != 0x5A)
        return -6;
    return 0;
}

int XFlashReadFlashInfo(BromIo *io, uint8_t storage, uint8_t *version,
                        uint8_t *raw, size_t raw_capacity) {
    if (!io || !io->write || !io->read || !version || !raw) return -1;
    if (raw_capacity < 0x1240) return -2;
    const uint8_t command = 0xA7;
    if (!write_all(io, &command, 1)) return -3;
    if (!write_all(io, &storage, 1)) return -4;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -5;
    if (ack != 0x5A) return -6;
    if (!read_exact(io, version, 1)) return -7;
    // v1 is the only response layout recovered from the 5.2404 library so
    // far.  Older storage-specific commands have a different response shape.
    if (*version != 1) return -8;
    if (!read_exact(io, raw, 0x1240)) return -9;
    return 0;
}

int XFlashWriteCustFlashInfo(BromIo *io, uint8_t storage,
                            const uint8_t *data, size_t length) {
    if (!io || !io->write || !io->read || !data) return -1;
    if (length != 0x80) return -2;
    const uint8_t command = 0xA8;
    if (!write_all(io, &command, 1)) return -3;
    if (!write_all(io, &storage, 1)) return -4;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -5;
    if (ack != 0x5A) return -6;
    if (!write_all(io, data, length)) return -7;
    return 0;
}

static bool legacy_otp_is_mmc(uint8_t storage)
{
    // HW_STORAGE_EMMC == 2, HW_STORAGE_SDMMC == 3 in DOWNLOAD.H.
    return storage == 2 || storage == 3;
}

static int legacy_otp_send_header(BromIo *io, uint8_t storage,
                                  uint8_t legacy_command,
                                  uint8_t mmc_command, uint32_t offset,
                                  uint32_t length, uint64_t block_number)
{
    uint8_t buffer[17]; // command + offset + length + eMMC block number
    size_t n = 0;
    const bool mmc = legacy_otp_is_mmc(storage);
    buffer[n++] = mmc ? mmc_command : legacy_command;
    put_be32(buffer + n, offset);
    n += 4;
    put_be32(buffer + n, length);
    n += 4;
    if (mmc) {
        put_be32(buffer + n, (uint32_t)(block_number >> 32));
        n += 4;
        put_be32(buffer + n, (uint32_t)block_number);
        n += 4;
    }
    return write_all(io, buffer, n) ? 0 : -2;
}

int XFlashLegacyOtpCheckDevice(BromIo *io, uint8_t storage)
{
    if (!io || !io->write || !io->read) return -1;
    const uint8_t command = legacy_otp_is_mmc(storage) ? 0x99 : 0xE9;
    if (!write_all(io, &command, 1)) return -2;
    uint8_t ack = 0xFF;
    if (!read_exact(io, &ack, 1)) return -3;
    return ack == 0 ? 0 : -4;
}

int XFlashLegacyOtpGetSize(BromIo *io, uint8_t storage, uint32_t *size)
{
    if (!io || !io->write || !io->read || !size) return -1;
    const uint8_t command = legacy_otp_is_mmc(storage) ? 0x9B : 0xEB;
    if (!write_all(io, &command, 1)) return -2;
    uint8_t ack = 0xFF;
    if (!read_exact(io, &ack, 1)) return -3;
    if (ack != 0) return -4;
    uint8_t bytes[4];
    if (!read_exact(io, bytes, sizeof(bytes))) return -5;
    *size = get_be32(bytes);
    return 0;
}

int XFlashLegacyOtpRead(BromIo *io, uint8_t storage, uint32_t offset,
                        uint32_t length, uint8_t *data, uint64_t block_number)
{
    if (!io || !io->write || !io->read || (!data && length)) return -1;
    const int rc = legacy_otp_send_header(io, storage, 0xEB, 0x9B, offset,
                                          length, block_number);
    if (rc != 0) return rc;
    const uint32_t unit = legacy_otp_is_mmc(storage) ? 1 : 2;
    for (uint32_t done = 0; done < length; done += unit) {
        uint8_t status = 0xFF;
        if (!read_exact(io, &status, 1)) return -4;
        if (status != 0) return -5;
        const uint32_t remain = length - done;
        const uint32_t n = remain < unit ? remain : unit;
        if (!read_exact(io, data + done, n)) return -6;
    }
    return 0;
}

int XFlashLegacyOtpWrite(BromIo *io, uint8_t storage, uint32_t offset,
                         uint32_t length, const uint8_t *data,
                         uint64_t block_number)
{
    if (!io || !io->write || !io->read || (!data && length)) return -1;
    const int rc = legacy_otp_send_header(io, storage, 0xEC, 0x9C, offset,
                                          length, block_number);
    if (rc != 0) return rc;
    const uint32_t unit = legacy_otp_is_mmc(storage) ? 1 : 2;
    for (uint32_t done = 0; done < length; done += unit) {
        uint8_t chunk[2];
        const uint32_t remain = length - done;
        const uint32_t n = remain < unit ? remain : unit;
        if (unit == 1) {
            chunk[0] = data[done];
        } else if (n == 2) {
            // The legacy NAND DA command transports each OTP word high byte
            // first (FUN_1005f510).
            chunk[0] = data[done + 1];
            chunk[1] = data[done];
        } else {
            chunk[0] = data[done];
        }
        if (!write_all(io, chunk, n)) return -4;
        uint8_t status_bytes[4];
        if (!read_exact(io, status_bytes, sizeof(status_bytes))) return -5;
        if (get_be32(status_bytes) != 0) return -6;
    }
    return 0;
}

int XFlashLegacyOtpLockCheck(BromIo *io, uint8_t storage,
                             uint64_t block_number, uint32_t *status)
{
    if (!io || !io->write || !io->read || !status) return -1;
    const bool mmc = legacy_otp_is_mmc(storage);
    uint8_t command = mmc ? 0x9E : 0xEE;
    if (!write_all(io, &command, 1)) return -2;
    if (mmc) {
        uint8_t block[8];
        put_be32(block, (uint32_t)(block_number >> 32));
        put_be32(block + 4, (uint32_t)block_number);
        if (!write_all(io, block, sizeof(block))) return -3;
    }
    uint8_t bytes[4];
    if (!read_exact(io, bytes, sizeof(bytes))) return -4;
    *status = get_be32(bytes);
    return 0;
}

int XFlashLegacyOtpLock(BromIo *io, uint8_t storage, uint64_t block_number)
{
    if (!io || !io->write || !io->read) return -1;
    uint32_t status = 0;
    const int check_rc = XFlashLegacyOtpLockCheck(io, storage, block_number,
                                                  &status);
    if (check_rc != 0) return check_rc;
    // 0xC39 is the legacy "OTP is unlocked" response.  Treat an already
    // locked OTP as a successful lock operation.
    if (status != 0xC39) return 0;
    const bool mmc = legacy_otp_is_mmc(storage);
    uint8_t command = mmc ? 0x9D : 0xED;
    if (!write_all(io, &command, 1)) return -2;
    if (mmc) {
        uint8_t block[8];
        put_be32(block, (uint32_t)(block_number >> 32));
        put_be32(block + 4, (uint32_t)block_number);
        if (!write_all(io, block, sizeof(block))) return -3;
    }
    uint8_t bytes[4];
    if (!read_exact(io, bytes, sizeof(bytes))) return -4;
    return get_be32(bytes) == 0 ? 0 : -5;
}

int XFlashRehabilitate(BromIo *io, uint32_t device_status)
{
    if (!io || !io->write || !io->read) return -1;
    const uint8_t command = 0xD9;
    if (!write_all(io, &command, 1)) return -2; // DA_FINISH_CMD
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -3;
    if (ack != 0x5A) return -4;
    uint8_t status[4];
    put_be32(status, device_status);
    if (!write_all(io, status, sizeof(status))) return -5;
    if (!read_exact(io, &ack, 1)) return -6;
    if (ack != 0x5A) return -7;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return 0;
}

int XFlashSetupUsbDlEx(BromIo *io, uint8_t enable_hs, uint16_t pid,
                       uint16_t vid)
{
    if (!io || !io->write || !io->read) return -1;
    uint8_t command[6];
    command[0] = 0x73;
    command[1] = enable_hs ? 1 : 0;
    put_be16(command + 2, pid);
    put_be16(command + 4, vid);
    if (!write_all(io, command, sizeof(command))) return -2;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -3;
    return ack == 0x5A ? 0 : -4;
}

int XFlashDisableEmmcHwResetPin(BromIo *io)
{
    if (!io || !io->write || !io->read) return -1;
    const uint8_t command = 0x64; // DA_SDMMC_RESET_DIS_CMD
    if (!write_all(io, &command, 1)) return -2;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -3;
    return ack == 0x5A ? 0 : -4;
}

int XFlashSetEmmcHwResetPin(BromIo *io, uint32_t value)
{
    // 5.2404 FlashTool_SetEMMCHWResetPin -> flashtool_device_control
    // (DEV_DA_SET_EMMC_HWRESET_PIN = 0x103) -> XFlash 0x020007.
    return xflash_device_ctrl_u32(io, 0x020007u, value) ? 0 : -2;
}

int XFlashReadImeiPidSwv(BromIo *io, uint8_t *imei, uint8_t *pid,
                         uint8_t *swv)
{
    if (!io || !io->write || !io->read || !imei || !pid || !swv) return -1;
    const uint8_t command = 0xA6;
    if (!write_all(io, &command, 1)) return 1;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return 2;
    if (ack != 0x5A) {
        uint8_t bytes[4];
        if (!read_exact(io, bytes, sizeof(bytes))) return 3;
        return (int)get_be32(bytes);
    }
    // FUN_1004c440 zeroes each destination before reading it.
    std::memset(imei, 0, 16);
    if (!read_exact(io, imei, 16)) return 4;
    std::memset(pid, 0, 64);
    if (!read_exact(io, pid, 64)) return 5;
    std::memset(swv, 0, 128);
    if (!read_exact(io, swv, 128)) return 6;
    return 0;
}

int XFlashGetPlSecVersion(BromIo *io, uint32_t *bl_sec_version)
{
    if (!io || !io->write || !io->read || !bl_sec_version) return -1;
    const uint8_t command = 0xBF; // CMD_Secure_USB_GetBLSecVersion
    if (!write_all(io, &command, 1)) return -2;
    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return -3;
    if (ack != 0x5A) return -4;
    uint8_t bytes[4];
    if (!read_exact(io, bytes, sizeof(bytes))) return -5;
    *bl_sec_version = get_be32(bytes);
    return 0;
}

int XFlashGetRpmbStatus(BromIo *io, uint32_t *rpmb_status)
{
    if (!io || !io->write || !io->read || !rpmb_status) return -1;
    std::vector<uint8_t> payload;
    if (!xflash_device_ctrl_query(io, 0x040010u, &payload)) return -2;
    if (payload.size() == 4) {
        *rpmb_status = get_le32(payload.data());
    } else if (payload.size() == 1) {
        *rpmb_status = payload[0];
    } else {
        return -3;
    }
    return 0;
}

static int xflash_read_status_after_non_ack(BromIo *io, int read_error)
{
    uint8_t status[4];
    if (!read_exact(io, status, sizeof(status))) return read_error;
    return (int)get_be32(status);
}

int XFlashUpdateFlashToolConfig(BromIo *io, uint32_t config)
{
    if (!io || !io->write || !io->read) return 1;

    // v1 DA_cmd::CMD_UpdateFlashToolCfg (FUN_1005d9b0) writes the command
    // byte, then waits for the Z allowance byte before sending the BE32
    // FlashToolCfg_T.  After the config ACK it consumes four more Z ACKs
    // ("backup", "ack", "erase", "update"); every non-Z answer consumes a
    // BE32 status word and is returned verbatim.
    const uint8_t command = 0xE1;
    if (!write_all(io, &command, 1)) return 1;

    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return 2;
    if (ack != 0x5A)
        return xflash_read_status_after_non_ack(io, 3);

    uint8_t word[4] = {
        (uint8_t)(config >> 24), (uint8_t)(config >> 16),
        (uint8_t)(config >> 8), (uint8_t)config
    };
    if (!write_all(io, word, sizeof(word))) return 5;

    if (!read_exact(io, &ack, 1)) return 6;
    if (ack != 0x5A) return 0;  // "status is no changed, bypass update"

    if (!read_exact(io, &ack, 1)) return 7;
    if (ack != 0x5A)
        return xflash_read_status_after_non_ack(io, 8);
    if (!read_exact(io, &ack, 1)) return 10;
    if (ack != 0x5A)
        return xflash_read_status_after_non_ack(io, 11);
    if (!read_exact(io, &ack, 1)) return 13;
    if (ack != 0x5A)
        return xflash_read_status_after_non_ack(io, 14);
    if (!read_exact(io, &ack, 1)) return 16;
    if (ack != 0x5A)
        return xflash_read_status_after_non_ack(io, 17);
    return 0;
}

int XFlashEnableDram(BromIo *io, uint32_t dram_version,
                     const uint8_t *configuration, uint32_t configuration_length,
                     uint32_t apply_word, XFlashDramInfo *out)
{
    if (!io || !io->write || !io->read || !out) return 1;
    std::memset(out, 0, sizeof(*out));

    // DA_cmd::CMD_EnableDRAM selects one of the SV5 EMI_SETTINGS layouts by
    // m_ver.  The configuration always starts at the anonymous union at
    // DRAM_SETTING+0xa0.
    uint32_t expected_length = 0;
    switch (dram_version) {
        case 6: expected_length = 0x3c; break;
        case 7: expected_length = 0x40; break;
        case 8: expected_length = 0x88; break;
        case 10: expected_length = 0xb8; break;
        case 11: expected_length = 0xa8; break;
        default: break;
    }
    if (expected_length != 0 &&
        (!configuration || configuration_length != expected_length))
        return 4;

    const uint8_t command = 0xE8; // DA_ENABLE_DRAM
    if (!write_all(io, &command, 1)) return 1;
    if (!memtest_write_u32(io, dram_version)) return 4;

    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return 5;
    if (ack != 0x5A) return 6;

    if (expected_length != 0) {
        uint32_t device_length = 0;
        if (!memtest_read_u32(io, &device_length)) return 10;
        if (device_length != expected_length) {
            const uint8_t nack = 0xA5;
            return write_all(io, &nack, 1) ? 0x0D : 0x0C;
        }
        const uint8_t ok = 0x5A;
        if (!write_all(io, &ok, 1)) return 0x0B;
        if (!write_all(io, configuration, expected_length)) return 0x0E;

        uint16_t checksum = 0;
        for (uint32_t i = 0; i < expected_length; ++i)
            checksum = (uint16_t)(checksum + configuration[i]);
        uint8_t checksum_bytes[2];
        if (!read_exact(io, checksum_bytes, sizeof(checksum_bytes)))
            return 0x0F;
        if (get_be16(checksum_bytes) != checksum) {
            const uint8_t nack = 0xA5;
            return write_all(io, &nack, 1) ? 0x11 : 0x10;
        }
        if (!write_all(io, &ok, 1)) return 0x12;
    }

    if (!memtest_write_u32(io, apply_word)) return 0x13;

    uint32_t status = 0;
    if (!memtest_read_u32(io, &status)) return 0x14;
    out->status = status;
    if (status != 0) return (int)status;

    uint8_t type_and_chip_select[2];
    if (!read_exact(io, type_and_chip_select,
                    sizeof(type_and_chip_select)))
        return 0x15;
    out->type = type_and_chip_select[0];
    out->chip_select = type_and_chip_select[1];

    uint8_t size_bytes[8];
    if (!read_exact(io, size_bytes, sizeof(size_bytes))) return 0x16;
    out->size = ((uint64_t)get_be32(size_bytes) << 32) |
                (uint64_t)get_be32(size_bytes + 4);
    return 0;
}

int XFlashPostProcess(BromIo *io, XFlashPostProcessInitCb init_cb,
                      void *init_context, XFlashPostProcessCb progress_cb,
                      void *progress_context)
{
    if (!io || !io->write || !io->read) return 1;

    // DA_POST_PROCESS is the legacy raw command 0xD1 (the XFlash flow wrapper
    // is not used).  Every fixed-width field is big-endian.
    const uint8_t command = 0xD1;
    if (!write_all(io, &command, 1)) return 1;

    uint8_t ack = 0;
    if (!read_exact(io, &ack, 1)) return 2;
    // A5 ("no MAC needed") and any other non-5A reply take the v1 bypass
    // path.  The byte is logged, not returned as an error.
    if (ack != 0x5A) return 0;

    uint8_t bytes[4];
    if (!read_exact(io, bytes, sizeof(bytes))) return 3;
    const uint32_t times = get_be32(bytes);

    for (uint32_t attempt = 0; attempt < times; ++attempt) {
        // Wait for the SEC_INFO header.  A non-5A reply carries a BE32
        // status.  BFD/C02 mean the post-process may be skipped and v1
        // returns success.
        if (!read_exact(io, &ack, 1)) return 2;
        if (ack != 0x5A) {
            const int status = xflash_read_status_after_non_ack(io, 3);
            if (status == 0xBFD || status == 0xC02) return 0;
            return status;
        }

        // SEC_INFO hash completion.
        if (!read_exact(io, &ack, 1)) return 5;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 6);

        // SEC_RO hash completion.
        if (!read_exact(io, &ack, 1)) return 7;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 8);

        if (init_cb) init_cb(init_context);

        if (!read_exact(io, &ack, 1)) return 9;
        const uint32_t code_mac_num = ack;
        const uint32_t total = code_mac_num + 2;
        uint32_t progress_step = 1;   // mirrors iStack_4c in v1
        uint32_t progress_value = 100; // mirrors iVar2 in v1

        for (uint32_t i = 0; i < code_mac_num; ++i) {
            // One completion byte per CODE_MAC; its value is not checked by
            // v1, only the transfer result is.
            if (!read_exact(io, &ack, 1)) return 10;
            if (progress_cb) {
                progress_cb(
                    (unsigned char)(progress_value / total),
                    progress_context);
            }
            ++progress_step;
            progress_value += 100;
        }

        if (!read_exact(io, &ack, 1)) return 11;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 12);

        if (!read_exact(io, &ack, 1)) return 13;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 14);

        if (!read_exact(io, &ack, 1)) return 15;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 16);

        if (progress_cb) {
            ++progress_step;
            progress_cb((unsigned char)((progress_step * 100) / total),
                        progress_context);
        }

        if (!read_exact(io, &ack, 1)) return 17;
        if (ack != 0x5A) return xflash_read_status_after_non_ack(io, 18);

        if (progress_cb) {
            // The extra +1 intentionally mirrors v1's callback arithmetic.
            progress_cb(
                (unsigned char)(((progress_step + 1) * 100) / total),
                progress_context);
        }

        if (!read_exact(io, bytes, sizeof(bytes))) return 19;
        const uint32_t status = get_be32(bytes);
        if (status != 0) return (int)status;
    }
    return 0;
}

int XFlashReadEfuse(BromIo *io, uint8_t *out, size_t capacity, size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!io || !io->write || !io->read || !out || capacity == 0)
        return -1;

    // Penumbra's XFlash::read_efuses(): cmd(0x01000F) + status, send the
    // 0xF8-byte zero yield argument + status, read one raw data packet, then
    // send a four-byte zero acknowledgement and consume its status packet.
    if (!xflash_send_u32(io, 0x01000Fu))
        return -2;
    if (!xflash_read_status(io))
        return -3;
    uint8_t yield_arg[0xF8];
    std::memset(yield_arg, 0, sizeof(yield_arg));
    if (!xflash_send(io, yield_arg, (uint32_t)sizeof(yield_arg)))
        return -4;
    if (!xflash_read_status(io))
        return -5;

    std::vector<uint8_t> payload;
    if (!xflash_read_packet(io, &payload))
        return -6;
    if (payload.empty())
        return -7;
    if (payload.size() > capacity)
        return -8;
    std::memcpy(out, payload.data(), payload.size());
    if (out_len) *out_len = payload.size();

    uint8_t ack[4] = {0, 0, 0, 0};
    if (!xflash_send(io, ack, (uint32_t)sizeof(ack)))
        return -9;
    if (!xflash_read_status(io))
        return -10;
    return 0;
}

int XFlashWriteEfuse(BromIo *io, const uint8_t *data, size_t length)
{
    constexpr size_t kEfuseImageSize = 0x42D4;
    if (!io || !io->write || !io->read || !data)
        return -1;
    if (length != kEfuseImageSize)
        return -2;

    // Penumbra's XFlash::write_efuses(): cmd(0x01000E) + status, send_data
    // (raw image packet + zero yield-argument packet) + one status, then wait
    // for the final slow-burn status with an extended timeout.
    if (!xflash_send_u32(io, 0x01000Eu))
        return -3;
    if (!xflash_read_status(io))
        return -4;
    if (!xflash_send(io, data, (uint32_t)length))
        return -5;
    uint8_t yield_arg[0xF8];
    std::memset(yield_arg, 0, sizeof(yield_arg));
    if (!xflash_send(io, yield_arg, (uint32_t)sizeof(yield_arg)))
        return -6;
    if (!xflash_read_status(io))
        return -7;
    if (!xflash_read_status(io))
        return -8;
    return 0;
}

} // namespace spft
