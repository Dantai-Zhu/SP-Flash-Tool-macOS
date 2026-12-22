// SP Flash Tool macOS compatibility core.
//
// The Windows/Linux release ships the download engine as a closed-source
// library.  This file is the macOS replacement for the exported ABI used by
// the Qt front-end.  It is written from the public BootRom headers and the
// behaviour observed in the MediaTek library.  Operations that need a real
// MTK device are implemented by the transport layer (see DeviceBackend).
//
// The functions use C linkage because the front-end was compiled against the
// original export library.

#include "BootRom/flashtool_api.h"
#include "BootRom/flashtool_handle.h"
#include "BootRom/flashtoolex_api.h"
#include "BootRom/brom.h"
#include "BootRom/com_enum.h"
#include "BootRom/SLA_Challenge.h"
#include "BootRom/internal_api.h"
#include "BootRom/host.h"
#include "BootRom/type_define.h"
#include "CoreCompat/CoreCompatInternal.h"
#include "CoreCompat/DaLoader.h"
#include "CoreCompat/SlaCrypto.h"
#include "Logger/Log.h"

#if defined(__APPLE__)
#include "Host/Inc/DeviceConn.h"
#include "Host/Mac/BromProtocol.h"
#include "Host/Mac/UsbTransport.h"
#endif

#include <cstdint>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <new>
#include <string>
#include <vector>
#include <memory>
#include <utility>
#include <thread>
#include <chrono>
#include <openssl/evp.h>

// ---------------------------------------------------------------------------
// Opaque handle implementations
// ---------------------------------------------------------------------------
struct AUTH_HANDLE {
    std::string path;
    bool loaded = false;
};
struct DA_HANDLE {
    std::string path;
    bool loaded = false;
    std::vector<unsigned char> data;
};
struct SCERT_HANDLE {
    std::string path;
    bool loaded = false;
};
struct RB_HANDLE {
    std::vector<RB_INFO> entries;
    NUTL_AddrTypeFlag_E addr_type_flag = (NUTL_AddrTypeFlag_E)0;
};
struct FLASHTOOL_API_HANDLE {
    bool connected = false;
    std::string port_name;
    std::string last_error;
    BOOT_RESULT boot_result{};
    DA_REPORT_T da_report{};
    bool bootrom_connected = false;
    bool pl_challenge_enabled = false;
    int da_finish_cmd_status = 0;
    uint32_t modem_type = 0; // ModemType_E; populated by Efuse reads in v1
    void *usb_handle = nullptr;
    DL_HANDLE_T dl_handle = nullptr;
    uint64_t otp_block_num = 0;
    int *stop_flag_ptr = nullptr;
};

static std::string g_last_error;
static BOOT_RESULT g_boot_result{};
// The C++ core has no knowledge of Qt types.  The Qt callback reads this
// string when a download callback is emitted so the progress bar can show the
// partition currently being written (5.2404's [partition] Download Flash xx%).
static std::string g_current_download_partition;
extern "C" const char *FlashTool_GetCurrentDownloadPartition(void)
{
    return g_current_download_partition.c_str();
}

template <typename T>
static void safe_zero(T *p) { if (p) std::memset(p, 0, sizeof(T)); }

static int fail_operation(const char *msg)
{
    g_last_error = msg ? msg : "operation unavailable";
    return -1;
}

FLASHTOOL_API_HANDLE_T spft_create_handle_for_dl(DL_HANDLE_T dl)
{
    FLASHTOOL_API_HANDLE_T h = new FLASHTOOL_API_HANDLE();
    h->dl_handle = dl;
    return h;
}

void spft_destroy_handle(FLASHTOOL_API_HANDLE_T handle)
{
    delete handle;
}

static uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Extract the EMI (DRAM configuration) blob from a preloader image.  This is
// the same layout mtkclient's DAconfig.m_extract_emi() locates: either a
// "MMM\\x01\\x38\\0\\0\\0" wrapped section or a raw "MTK_BIN" preloader with
// the EMI payload immediately after its 0xC-byte header.
std::vector<unsigned char> spft_extract_preloader_emi(
        const std::vector<unsigned char> &input)
{
    static const unsigned char wrapper[8] =
        {0x4D, 0x4D, 0x4D, 0x01, 0x38, 0x00, 0x00, 0x00};
    static const char loader_magic[] = "MTK_BLOADER_INFO_v";
    static const char bin_magic[] = "MTK_BIN";
    std::vector<unsigned char> data = input;

    auto it = std::search(data.begin(), data.end(), wrapper, wrapper + 8);
    if (it != data.end()) {
        data.erase(data.begin(), it);
        if (data.size() < 0x30)
            return {};
        uint32_t mlen = read_le32(&data[0x20]);
        uint32_t siglen = read_le32(&data[0x2C]);
        if (mlen > data.size())
            mlen = (uint32_t)data.size();
        if (mlen < siglen)
            return {};
        data.resize(mlen - siglen);
        if (data.size() < 4)
            return {};
        uint32_t dram_size = read_le32(&data[data.size() - 4]);
        if (dram_size == 0) {
            if (data.size() <= 0x800)
                return {};
            data.resize(data.size() - 0x800);
            dram_size = read_le32(&data[data.size() - 4]);
        }
        if (dram_size == 0 || (size_t)dram_size + 4 > data.size())
            return {};
        data.assign(data.end() - (ptrdiff_t)dram_size - 4, data.end() - 4);
        return data;
    }

    auto text = std::search(data.begin(), data.end(),
                            loader_magic, loader_magic + sizeof(loader_magic) - 1);
    if (text == data.begin() && !data.empty()) {
        // XFlash preloaders can place the BLOADER header at the beginning;
        // the whole (EMI-stripped) buffer is then accepted by INIT_EXT_RAM.
        return data;
    }
    auto bin = std::search(data.begin(), data.end(),
                           bin_magic, bin_magic + sizeof(bin_magic) - 1);
    if (bin == data.end())
        return {};
    const size_t offset = (size_t)(bin - data.begin()) + 0xC;
    if (offset >= data.size())
        return {};
    return std::vector<unsigned char>(data.begin() + offset, data.end());
}

int spft_fill_partition_info(DL_HANDLE *dl, PART_INFO *out,
                             unsigned int max_count, unsigned int *out_count)
{
    if (!dl)
        return -1;
    if (out_count)
        *out_count = (unsigned int)dl->roms.size();
    if (!out)
        return S_DONE;
    const unsigned int n = std::min((unsigned int)dl->roms.size(), max_count);
    for (unsigned int i = 0; i < n; ++i) {
        const ROM_INFO &rom = dl->roms[i];
        std::memset(&out[i], 0, sizeof(out[i]));
        std::strncpy(out[i].name, rom.name, sizeof(out[i].name) - 1);
        // Partition lookups (CDLProxyImpl::FindPartition) and the scatter's
        // ROM_INFO names are case-sensitive.  FlashTool_ReadPartitionInfo
        // must keep the original scatter/GPT name casing; forcing uppercase
        // made Firmware Upgrade fail with "nvcfg: Failed to get PMT info.".
        out[i].begin_addr = rom.begin_addr;
        out[i].image_length = rom.partition_size ? rom.partition_size : rom.filesize;
        out[i].part_id = rom.part_id;
    }
    return S_DONE;
}

// ---------------------------------------------------------------------------
// Encrypted scatter/INI helper (FlashTool_DecryptINI, 5.2404 x86 oracle)
// ---------------------------------------------------------------------------
static uint32_t spft_ini_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool spft_ini_make_so_key(const unsigned char *src,
                                 unsigned int src_len, unsigned char key[16])
{
    if (!src || src_len != 16)
        return false;
    static const unsigned char order[8] = {6, 7, 4, 5, 2, 3, 0, 1};
    unsigned char swapped[32];
    for (int i = 0; i < 32; i += 8)
        for (int j = 0; j < 8; ++j)
            swapped[i + j] = src[i + order[j]];
    for (int i = 0; i < 4; ++i) {
        char hex[9];
        std::memcpy(hex, swapped + i * 8, 8);
        hex[8] = 0;
        char *end = nullptr;
        const unsigned long w = std::strtoul(hex, &end, 16);
        if (end != hex + 8)
            return false;
        key[i * 4 + 0] = (unsigned char)w;
        key[i * 4 + 1] = (unsigned char)(w >> 8);
        key[i * 4 + 2] = (unsigned char)(w >> 16);
        key[i * 4 + 3] = (unsigned char)(w >> 24);
    }
    return true;
}

static int spft_ini_decrypt_so(unsigned char *data, uint32_t offset,
                               uint32_t length, const unsigned char key[16],
                               uint32_t mode)
{
    static const unsigned char iv0[16] = {
        0x59, 0x32, 0x8d, 0x6c, 0x12, 0x14, 0x91, 0x86,
        0x12, 0x54, 0x97, 0x55, 0x57, 0x32, 0x8d, 0x6c
    };
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return 0x17e1;
    std::vector<unsigned char> plain(length);
    int ok = 1;
    if (mode == 1) {
        // The SO routine re-initialises its IV for every 16-byte block.
        for (uint32_t pos = 0; pos < length && ok; pos += 16) {
            int outl = 0, fin = 0;
            ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
                                    key, iv0) == 1 &&
                 EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
                 EVP_DecryptUpdate(ctx, plain.data() + pos, &outl,
                                   data + offset + pos, 16) == 1 &&
                 EVP_DecryptFinal_ex(ctx, plain.data() + pos + outl,
                                     &fin) == 1 &&
                 outl + fin == 16;
        }
    } else {
        int outl = 0, fin = 0;
        ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
                                key, iv0) == 1 &&
             EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
             EVP_DecryptUpdate(ctx, plain.data(), &outl, data + offset,
                               (int)length) == 1 &&
             EVP_DecryptFinal_ex(ctx, plain.data() + outl, &fin) == 1 &&
             outl + fin == (int)length;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        return 0x17e1;
    std::memcpy(data + offset, plain.data(), length);
    return S_DONE;
}

static int spft_ini_decrypt_legacy(unsigned char *data, uint32_t offset,
                                   uint32_t length, const unsigned char *key,
                                   unsigned int key_len)
{
    if (key_len != 32 || length > 0x7fffffffu)
        return 0x17e1;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return 0x17e1;
    std::vector<unsigned char> plain(length);
    int outl = 0, fin = 0;
    const int ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_ecb(), nullptr,
                                       key, nullptr) == 1 &&
                   EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
                   EVP_DecryptUpdate(ctx, plain.data(), &outl,
                                     data + offset, (int)length) == 1 &&
                   EVP_DecryptFinal_ex(ctx, plain.data() + outl, &fin) == 1 &&
                   outl + fin == (int)length;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        return 0x17e1;
    std::memcpy(data + offset, plain.data(), length);
    return S_DONE;
}

extern "C" {

// ---------------------------------------------------------------------------
// AUTH
// ---------------------------------------------------------------------------
int AUTH_Create(AUTH_HANDLE_T *p_auth_handle)
{
    if (!p_auth_handle) return -1;
    *p_auth_handle = new AUTH_HANDLE();
    return S_DONE;
}
int AUTH_Destroy(AUTH_HANDLE_T *p_auth_handle)
{
    if (!p_auth_handle) return -1;
    delete *p_auth_handle;
    *p_auth_handle = nullptr;
    return S_DONE;
}
int AUTH_IsReady(AUTH_HANDLE_T auth_handle, AUTH_INFO *p_auth_info, _BOOL)
{
    if (p_auth_info) {
        std::memset(p_auth_info, 0, sizeof(*p_auth_info));
        if (auth_handle) {
            std::strncpy((char *)p_auth_info, "", sizeof(*p_auth_info) - 1);
        }
    }
    return auth_handle && auth_handle->loaded ? S_DONE : -1;
}
int AUTH_Load(AUTH_HANDLE_T auth_handle, const char *auth_filepath)
{
    if (!auth_handle || !auth_filepath) return -1;
    auth_handle->path = auth_filepath;
    auth_handle->loaded = true;
    return S_DONE;
}
int AUTH_Unload(AUTH_HANDLE_T auth_handle)
{
    if (auth_handle) { auth_handle->path.clear(); auth_handle->loaded = false; }
    return S_DONE;
}

// ---------------------------------------------------------------------------
// DA
// ---------------------------------------------------------------------------
int DA_Create(DA_HANDLE_T *p_da_handle)
{
    if (!p_da_handle) return -1;
    *p_da_handle = new DA_HANDLE();
    return S_DONE;
}
int DA_Destroy(DA_HANDLE_T *p_da_handle)
{
    if (!p_da_handle) return -1;
    delete *p_da_handle;
    *p_da_handle = nullptr;
    return S_DONE;
}
int DA_GetInfo(DA_HANDLE_T da_handle, DA_INFO *p_da_info)
{
    if (!p_da_info) return -1;
    safe_zero(p_da_info);
    if (da_handle) {
        std::string v = "5.2404";
        std::strncpy(p_da_info->version, v.c_str(), sizeof(p_da_info->version) - 1);
        std::strncpy(p_da_info->filepath, da_handle->path.c_str(), sizeof(p_da_info->filepath) - 1);
        p_da_info->buf = da_handle->data.empty() ? nullptr : da_handle->data.data();
        p_da_info->buf_len = (unsigned int)da_handle->data.size();
    }
    return S_DONE;
}
int DA_IsReady(DA_HANDLE_T da_handle, DA_INFO *p_da_info, _BOOL)
{
    if (p_da_info) DA_GetInfo(da_handle, p_da_info);
    return (da_handle && da_handle->loaded) ? S_DONE : -1;
}
int DA_Load(DA_HANDLE_T da_handle, const char *da_filepath, _BOOL, _BOOL)
{
    if (!da_handle || !da_filepath) return -1;
    std::ifstream file(da_filepath, std::ios::binary | std::ios::ate);
    if (!file) return -1;
    const std::streamsize length = file.tellg();
    if (length <= 0) return -1;
    file.seekg(0, std::ios::beg);
    std::vector<unsigned char> data((size_t)length);
    if (!file.read((char *)data.data(), length)) return -1;
    da_handle->path = da_filepath;
    da_handle->data = std::move(data);
    da_handle->loaded = true;
    return S_DONE;
}
int DA_LoadBuf(DA_HANDLE_T da_handle, const unsigned char *da_buf, unsigned int uDaBufLen, _BOOL, _BOOL)
{
    if (!da_handle || !da_buf || uDaBufLen == 0) return -1;
    da_handle->data.assign(da_buf, da_buf + uDaBufLen);
    da_handle->path.clear();
    da_handle->loaded = true;
    return S_DONE;
}
int DA_Unload(DA_HANDLE_T da_handle)
{
    if (da_handle) { da_handle->loaded = false; da_handle->path.clear(); da_handle->data.clear(); }
    return S_DONE;
}

// ---------------------------------------------------------------------------
// DL (scatter / ROM list)
// ---------------------------------------------------------------------------
int DL_Create(DL_HANDLE_T *p_dl_handle)
{
    if (!p_dl_handle) return -1;
    *p_dl_handle = new DL_HANDLE();
    return S_DONE;
}
int DL_Destroy(DL_HANDLE_T *p_dl_handle)
{
    if (!p_dl_handle) return -1;
    delete *p_dl_handle;
    *p_dl_handle = nullptr;
    return S_DONE;
}
int DL_LoadScatter(DL_HANDLE_T dl_handle, const char *scatter_filepath, const char *)
{
    if (!dl_handle || !scatter_filepath) return -1;
    DL_HANDLE fresh;
    fresh.scatter_path = scatter_filepath;
    const int ret = spft_scatter_load(&fresh, scatter_filepath);
    if (ret != S_DONE)
        return ret;
    *dl_handle = std::move(fresh);
    return S_DONE;
}
int DL_LoadSCIScatter(DL_HANDLE_T dl_handle, const char *szSCI_filepath)
{ return DL_LoadScatter(dl_handle, szSCI_filepath, nullptr); }
int DL_AutoLoadRomImages(DL_HANDLE_T, const char *) { return S_DONE; }
int DL_CheckSecUnlockSecro(DL_HANDLE_T, int) { return 1; } /* not an unlock-secro image */
int DL_GetBMTBlockCount(DL_HANDLE_T, unsigned int *p) { if (p) *p = 0; return S_DONE; }
int DL_GetCount(DL_HANDLE_T dl_handle, unsigned short *p_rom_count)
{
    if (!p_rom_count) return -1;
    *p_rom_count = dl_handle ? (unsigned short)dl_handle->roms.size() : 0;
    return S_DONE;
}
int DL_GetDRAMSetting(DL_HANDLE_T, DRAM_SETTING *dram_cfg, DA_REPORT_T *da_report)
{ if (dram_cfg) std::memset(dram_cfg, 0, sizeof(*dram_cfg)); (void)da_report; return S_DONE; }
int DL_GetPlatformInfo(DL_HANDLE_T dl_handle, DL_PlatformInfo *pPlatformInfo)
{
    if (!pPlatformInfo) return -1;
    if (!dl_handle) {
        std::memset(pPlatformInfo, 0, sizeof(*pPlatformInfo));
        return S_DONE;
    }
    *pPlatformInfo = dl_handle->platform_info;
    return S_DONE;
}
int DL_GetScatterInfo(DL_HANDLE_T dl_handle, SCATTER_Head_Info *p_scatter_info)
{
    if (!p_scatter_info) return -1;
    if (!dl_handle) {
        std::memset(p_scatter_info, 0, sizeof(*p_scatter_info));
        return S_DONE;
    }
    *p_scatter_info = dl_handle->scatter_info;
    return S_DONE;
}
int DL_GetScatterVersion(DL_HANDLE_T dl_handle, char *version)
{
    if (!version) return -1;
    std::string v = dl_handle ? dl_handle->scatter_info.version : "";
    if (v.empty() && dl_handle) v = dl_handle->scatter_version;
    std::strcpy(version, v.c_str());
    return S_DONE;
}
int DL_IsComboSCI(DL_HANDLE_T dl_handle, bool &isCombo_SCI)
{ isCombo_SCI = dl_handle ? dl_handle->combo_sci : false; return S_DONE; }
int DL_Rom_GetInfoAll(DL_HANDLE_T dl_handle, ROM_INFO *p_rom_info, unsigned short max_rom_count)
{
    if (!dl_handle || !p_rom_info) return -1;
    unsigned short n = (unsigned short)std::min<size_t>(dl_handle->roms.size(), max_rom_count);
    for (unsigned short i = 0; i < n; ++i) p_rom_info[i] = dl_handle->roms[i];
    return S_DONE;
}
int DL_Rom_Load(DL_HANDLE_T, unsigned short, const char *) { return S_DONE; }
int DL_Rom_SetEnableAttr(DL_HANDLE_T dl_handle, unsigned short index, _BOOL attr)
{ if (dl_handle && index < dl_handle->roms.size()) dl_handle->roms[index].enable = attr ? _TRUE : _FALSE; return S_DONE; }
int DL_Rom_SetEnableAttrByRomName(DL_HANDLE_T dl_handle, const char *szRomName, _BOOL attr)
{
    if (!dl_handle || !szRomName) return -1;
    for (auto &r : dl_handle->roms) if (std::strcmp(r.name, szRomName) == 0) r.enable = attr ? _TRUE : _FALSE;
    return S_DONE;
}
int DL_Rom_Unload(DL_HANDLE_T, unsigned short) { return S_DONE; }
int DL_Rom_UnloadAll(DL_HANDLE_T) { return S_DONE; }
int DL_SetChecksumLevel(DL_HANDLE_T dl_handle, int level) { if (dl_handle) dl_handle->checksum_level = level; return S_DONE; }
int DL_SetStopLoadFlag(DL_HANDLE_T, int *) { return S_DONE; }
int DL_VerifyROMMemBuf(const DL_HANDLE_T, const RomMemChecksumArg *, RomMemChecksumResult *) { return S_DONE; }

// ---------------------------------------------------------------------------
// Readback
// ---------------------------------------------------------------------------
int RB_Create(RB_HANDLE_T *p_rb_handle)
{ if (!p_rb_handle) return -1; *p_rb_handle = new RB_HANDLE(); return S_DONE; }
int RB_Destroy(RB_HANDLE_T *p_rb_handle)
{ if (!p_rb_handle) return -1; delete *p_rb_handle; *p_rb_handle = nullptr; return S_DONE; }
int RB_Append(RB_HANDLE_T rb_handle, const char *rb_filepath, U64 rb_addr, U64 rb_len)
{
    if (!rb_handle) return -1;
    RB_INFO info{}; if (rb_filepath) std::strncpy(info.filepath, rb_filepath, sizeof(info.filepath)-1);
    info.output_type = RB_TO_FILE;
    info.readback_addr = rb_addr; info.readback_len = rb_len; info.enable = _TRUE;
    info.index = (unsigned short)rb_handle->entries.size();
    rb_handle->entries.push_back(info); return S_DONE;
}
int RB_ClearAll(RB_HANDLE_T rb_handle) { if (rb_handle) rb_handle->entries.clear(); return S_DONE; }
int RB_Delete(RB_HANDLE_T rb_handle, unsigned short index)
{ if (rb_handle && index < rb_handle->entries.size()) rb_handle->entries.erase(rb_handle->entries.begin()+index); return S_DONE; }
int RB_GetCount(RB_HANDLE_T rb_handle, unsigned short *p_rb_count)
{ if (p_rb_count) *p_rb_count = rb_handle ? (unsigned short)rb_handle->entries.size() : 0; return S_DONE; }
int RB_GetInfo(RB_HANDLE_T rb_handle, unsigned short index, RB_INFO *p_rb_info)
{ if (!rb_handle || !p_rb_info || index >= rb_handle->entries.size()) return -1; *p_rb_info = rb_handle->entries[index]; return S_DONE; }
static RB_INFO *rb_at(RB_HANDLE_T h, unsigned short i) { return (h && i < h->entries.size()) ? &h->entries[i] : nullptr; }
int RB_SetAddrTypeFlag(RB_HANDLE_T h, unsigned short i, NUTL_AddrTypeFlag_E f) { if(rb_at(h,i)){ h->addr_type_flag=f; return S_DONE; } return -1; }
int RB_GetAddrTypeFlag(RB_HANDLE_T h, NUTL_AddrTypeFlag_E *f) { if(!h||!f) return -1; *f=h->addr_type_flag; return S_DONE; }
int RB_SetEnableAttr(RB_HANDLE_T h, unsigned short i, _BOOL a) { auto *e = rb_at(h,i); if(e){ e->enable=a; return S_DONE; } return -1; }
int RB_SetFilepath(RB_HANDLE_T h, unsigned short i, const char *p) { auto *e = rb_at(h,i); if(e && p){ std::strncpy(e->filepath,p,sizeof(e->filepath)-1); e->filepath[sizeof(e->filepath)-1]=0; return S_DONE; } return -1; }
int RB_SetReadbackAddr(RB_HANDLE_T h, unsigned short i, U64 a) { auto *e = rb_at(h,i); if(e){ e->readback_addr=a; return S_DONE; } return -1; }
int RB_SetReadbackFlag(RB_HANDLE_T h, unsigned short i, NUTL_ReadFlag_E f) { auto *e = rb_at(h,i); if(e){ e->m_read_flag=f; return S_DONE; } return -1; }
int RB_SetReadbackLength(RB_HANDLE_T h, unsigned short i, U64 l) { auto *e = rb_at(h,i); if(e){ e->readback_len=l; return S_DONE; } return -1; }
int RB_SetReadbackPartition(RB_HANDLE_T h, unsigned short i, unsigned int id) { auto *e = rb_at(h,i); if(e){ e->part_id=id; return S_DONE; } return -1; }

// ---------------------------------------------------------------------------
// SCERT
// ---------------------------------------------------------------------------
int SCERT_Create(SCERT_HANDLE_T *p) { if(!p) return -1; *p = new SCERT_HANDLE(); return S_DONE; }
int SCERT_Destroy(SCERT_HANDLE_T *p) { if(!p) return -1; delete *p; *p=nullptr; return S_DONE; }
int SCERT_IsReady(SCERT_HANDLE_T h, SCERT_INFO *info, _BOOL)
{ if(info) std::memset(info,0,sizeof(*info)); return (h && h->loaded) ? S_DONE : -1; }
int SCERT_Load(SCERT_HANDLE_T h, const char *p) { if(!h||!p) return -1; h->path=p; h->loaded=true; return S_DONE; }
int SCERT_Unload(SCERT_HANDLE_T h) { if(h){h->loaded=false;h->path.clear();} return S_DONE; }

// ---------------------------------------------------------------------------
// Helpers / strings
// ---------------------------------------------------------------------------
const char *AddrTypeFlagToString(NUTL_AddrTypeFlag_E) { return "UNKNOWN"; }
const char *BBChipTypeToName(const BBCHIP_TYPE) { return "UNKNOWN"; }
const char *EmmcPartToString(EMMC_Part_E) { return "UNKNOWN"; }
const char *EraseFlagToString(NUTL_EraseFlag_E) { return "UNKNOWN"; }
const char *GetNandFlashNameByTypeId(unsigned short) { return "UNKNOWN"; }
const char *HWMemoryTypeToString(HW_MemoryType_E) { return "UNKNOWN"; }
const char *HWStorageTypeToString(HW_StorageType_E t)
{
    switch (t) {
    case HW_STORAGE_NAND: return "NAND";
    case HW_STORAGE_NOR: return "NOR";
    case HW_STORAGE_EMMC: return "EMMC";
    case HW_STORAGE_SDMMC: return "SDMMC";
    case HW_STORAGE_UFS: return "UFS";
    default: return "UNKNOWN";
    }
}
const char *StatusToString(int) { return "OK"; }
int ConvertDAReportToString(const DA_REPORT_T *report, char *hint, unsigned int hs,
                            char *detail, unsigned int ds)
{
    if (!report) {
        if (hint && hs) hint[0] = 0;
        if (detail && ds) detail[0] = 0;
        return S_DONE;
    }
    if (hint && hs) {
        if (report->m_bbchip_name[0])
            std::snprintf(hint, hs, "%s (HW Code: 0x%04x)", report->m_bbchip_name,
                          (unsigned)report->m_bbchip_hw_code);
        else
            std::snprintf(hint, hs, "MediaTek (HW Code: 0x%04x)",
                          (unsigned)report->m_bbchip_hw_code);
    }
    if (detail && ds) {
        std::snprintf(detail, ds,
                      "Chip: %s\nDA Version: %u.%u\nHW Code: 0x%04x\n"
                      "HW Version: 0x%04x\nSW Version: 0x%04x",
                      report->m_bbchip_name[0] ? report->m_bbchip_name : "Unknown",
                      (unsigned)report->m_da_major_ver,
                      (unsigned)report->m_da_minor_ver,
                      (unsigned)report->m_bbchip_hw_code,
                      (unsigned)report->m_bbchip_hw_ver,
                      (unsigned)report->m_bbchip_sw_ver);
    }
    return S_DONE;
}
static IMGDEC_HANDLE_T g_spft_imgdec_config = nullptr;

int GetCipherHeaderLen(void) { return 0x80; }
int FlashTool_DecryptImage_Config(FLASHTOOL_API_HANDLE_T ft_handle,
                                  IMGDEC_HANDLE_T imgdec_handle)
{
    // v1 FlashToolLib.v1.dll 0x100c95c0: a missing ft_handle is 0x17e8 and a
    // missing image-decrypt handle is 0x17e9.  The DLL otherwise installs the
    // handle in its global API context and returns S_DONE.
    if (!ft_handle)
        return 0x17e8;
    if (!imgdec_handle)
        return 0x17e9;
    g_spft_imgdec_config = imgdec_handle;
    return S_DONE;
}
int FlashTool_DecryptINI(unsigned char *FileBuf, unsigned char *AESKey,
                         unsigned int KeyLen)
{
    if (!FileBuf || !AESKey)
        return 0x17e1;
    if (spft_ini_u32(FileBuf) != 0x63636363u)
        return 0x17ea;
    const uint32_t cipher_offset = spft_ini_u32(FileBuf + 0x30);
    const uint32_t cipher_length = spft_ini_u32(FileBuf + 0x34);
    const uint32_t selector = spft_ini_u32(FileBuf + 0x38);
    const uint32_t mode = spft_ini_u32(FileBuf + 0x3c);
    if ((cipher_length & 0x0fu) != 0)
        return 0x17dc;
    if (cipher_length > 0x7fffffffu)
        return 0x17e1;
    if (cipher_length == 0)
        return S_DONE;
    if (cipher_offset > 0xffffffffu - cipher_length)
        return 0x17e1;
    unsigned char *data = FileBuf + 0x80 + cipher_offset;
    if (selector == 1) {
        unsigned char key[16];
        if (!spft_ini_make_so_key(AESKey, KeyLen, key))
            return 0x17e1;
        return spft_ini_decrypt_so(data, 0, cipher_length, key, mode);
    }
    if (selector == 0)
        return spft_ini_decrypt_legacy(data, 0, cipher_length, AESKey, KeyLen);
    return 0x17e1;
}
bool FlashTool_Chip_isOldArch(const char *chipname) { (void)chipname; return false; }

// ---------------------------------------------------------------------------
// DMA/download-engine low level functions
// ---------------------------------------------------------------------------
int Brom_DebugOff(void) { return S_DONE; }
int Brom_DebugOn(void) { return S_DONE; }
int Brom_Debug_SetLogFilename(const char *) { return S_DONE; }
int Brom_GetDLLInfo(const char **pp_version, const char **pp_release_type, const char **pp_build_date, const char **pp_load_path)
{
    if (pp_version) *pp_version = "5.2404";
    if (pp_release_type) *pp_release_type = "Release";
    if (pp_build_date) *pp_build_date = __DATE__;
    if (pp_load_path) *pp_load_path = "";
    return S_DONE;
}
int Brom_DownloadData_Ex(FLASHTOOL_API_HANDLE_T ft_handle,
                         FlashTool_BROM_DL_Arg *dl_arg,
                         FlashTool_Brom_DL_Result *result)
{
#if defined(__APPLE__)
    // v1 0x1000b360: after filling BromAdapter's 0xA4-byte BROM download
    // request (version 1, begin_addr, data pointer, data length) it calls
    // BromAdapter::DownloadData at +0xA8.  The original accepts only a
    // 32-bit BROM address/length and does not itself jump; the caller checks
    // dl_arg->is_jump and then calls Brom_JumpCmd_Ex.
    if (!ft_handle || !dl_arg)
        return fail_operation("Invalid BROM download arguments");
    if (!ft_handle->usb_handle)
        return fail_operation("BROM is not connected");
    if (dl_arg->begin_addr > 0xffffffffu ||
        dl_arg->dl_data_len > 0xffffffffu)
        return fail_operation("BROM download address or length is out of range");
    if (dl_arg->dl_data_len != 0 && !dl_arg->dl_data_buffer)
        return fail_operation("BROM download buffer is null");
    if (result)
        std::memset(result, 0, sizeof(*result));

    SpftUsbHandle *usb = (SpftUsbHandle *)ft_handle->usb_handle;
    if (dl_arg->m_cb_init)
        dl_arg->m_cb_init(dl_arg->m_cb_init_arg);
    uint16_t hw_code = ft_handle->boot_result.m_bbchip_hw_code;
    uint16_t hw_version = 0;
    if (spft_brom_get_hw_code(usb, &hw_code, &hw_version) != 0)
        return fail_operation("BROM GET_HW_CODE failed before download");
    const int rc = spft_brom_send_da(
        usb, (uint32_t)dl_arg->begin_addr,
        (const uint8_t *)dl_arg->dl_data_buffer,
        (size_t)dl_arg->dl_data_len, 0, hw_code);
    if (rc != 0)
        return fail_operation("BROM download data failed");
    if (dl_arg->m_cb_progress)
        dl_arg->m_cb_progress(100, (unsigned int)dl_arg->dl_data_len,
                              (unsigned int)dl_arg->dl_data_len,
                              dl_arg->m_cb_progress_arg);
    return S_DONE;
#else
    (void)ft_handle; (void)dl_arg; (void)result;
    return fail_operation("BROM download is not connected");
#endif
}
int Brom_JumpCmd_Ex(FLASHTOOL_API_HANDLE_T ft_handle,
                    FlashTool_BROM_DL_Arg *dl_arg, unsigned char bWaitForAck)
{
#if defined(__APPLE__)
    // v1 0x1000b090 calls BromAdapter::JumpCmd(+0x114) with jump_addr and
    // bWaitForAck.  Our shared BromJumpDa helper always performs the D5
    // address echo/status wait, which is the only mode used by the in-tree
    // caller (bWaitForAck == true).
    if (!ft_handle || !dl_arg)
        return fail_operation("Invalid BROM jump arguments");
    if (!ft_handle->usb_handle)
        return fail_operation("BROM is not connected");
    if (dl_arg->jump_addr > 0xffffffffu)
        return fail_operation("BROM jump address is out of range");
    (void)bWaitForAck;
    const int rc = spft_brom_jump_da((SpftUsbHandle *)ft_handle->usb_handle,
                                     (uint32_t)dl_arg->jump_addr);
    if (rc != 0)
        return fail_operation("BROM jump failed");
    // BROM no longer responds after the jump; the next stage is XFlash DA.
    ft_handle->bootrom_connected = false;
    ft_handle->pl_challenge_enabled = false;
    return S_DONE;
#else
    (void)ft_handle; (void)dl_arg; (void)bWaitForAck;
    return fail_operation("BROM jump is not connected");
#endif
}
int Brom_SendSCERTWithHandle(BROM_HANDLE_T, FLASHTOOL_API_HANDLE_T, const SCERT_ARG_S *, BOOT_RESULT *pRet, int *pBootstop)
{ if(pRet) std::memset(pRet,0,sizeof(*pRet)); if(pBootstop) *pBootstop=0; return fail_operation("BROM is not connected"); }
int Brom_Write16Cmd(BROM_HANDLE_T, HANDLE, unsigned int, unsigned short *, unsigned int) { return fail_operation("BROM is not connected"); }
int ComPortEnumerate(unsigned short *arr, unsigned short *count) { if(count) *count=0; (void)arr; return S_DONE; }
int ComPortEnumerateByArg(COM_ENUM_ARG *, COM_ENUM_PORT *, unsigned short *count) { if(count) *count=0; return S_DONE; }

// ---------------------------------------------------------------------------
// FlashTool API
// ---------------------------------------------------------------------------
int FlashTool_ChangeCOM_Ex(FLASHTOOL_API_HANDLE_T *p_ft_handle, COM_PORT_HANDLE *p_com_port)
{
    if (!p_ft_handle || !*p_ft_handle || !p_com_port)
        return fail_operation("Invalid COM port argument");
    if (p_com_port->type != COM_TYPE_NAME || !p_com_port->name ||
        !p_com_port->name[0])
        return fail_operation("COM port must be supplied by path on macOS");

    char error_text[256] = {0};
    SpftUsbHandle *new_handle =
        spft_usb_open(p_com_port->name, error_text, sizeof(error_text));
    if (!new_handle)
        return fail_operation(error_text[0] ? error_text
                                              : "cannot open the new USB port");

    FLASHTOOL_API_HANDLE_T h = *p_ft_handle;
    if (h->usb_handle)
        spft_usb_close((SpftUsbHandle *)h->usb_handle);
    h->usb_handle = new_handle;
    h->port_name = p_com_port->name;
    h->connected = true;
    return S_DONE;
}
int FlashTool_ChangeCOM(FLASHTOOL_API_HANDLE_T *p_ft_handle, unsigned char com_port)
{
    COM_PORT_HANDLE com = {};
    com.type = COM_TYPE_NUM;
    com.number = com_port;
    return FlashTool_ChangeCOM_Ex(p_ft_handle, &com);
}
int FlashTool_CheckUSBStatus(const FLASHTOOL_API_HANDLE_T h, const FlashTool_USB_Status_Arg *, FlashTool_USB_Status_Result *r)
{
    if (r) r->usb_speed_status = USB_STATUS_UNKNOWN;
    if (!h || !r || !h->usb_handle) return S_DONE;

    // IOUSBHost reports tIOUSBHostConnectionSpeed through the "USBSpeed"
    // registry property.  Map it to MediaTek's USB_SPEED_STATUS_E values.
    switch (spft_usb_speed_status((SpftUsbHandle *)h->usb_handle)) {
    case 1: r->usb_speed_status = USB_FULL_SPEED; break;       // full-speed (12 Mbps)
    case 3: r->usb_speed_status = USB_HIGH_SPEED; break;       // high-speed (480 Mbps)
    case 4: case 5: case 6: r->usb_speed_status = USB_ULTRA_HIGH_SPEED; break;
    default: r->usb_speed_status = USB_STATUS_UNKNOWN; break;  // low/none/unavailable
    }
    return S_DONE;
}
int FlashTool_Check_Battery(const FLASHTOOL_API_HANDLE_T h, const FlashTool_CheckBattery_Arg *, FlashTool_CheckBattery_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
    if (!h || !r) return S_INVALID_ARGUMENTS;
    if (!h->usb_handle) return fail_operation("BROM is not connected");

    uint32_t voltage = 0;
    int rc = spft_brom_check_battery((SpftUsbHandle *)h->usb_handle, &voltage);
    if (rc == -5) return S_UNSUPPORTED_OPERATION;
    if (rc != 0) return fail_operation("battery voltage command failed");
    r->bat_voltage_value = voltage;
    return S_DONE;
}
int FlashTool_Connect_BROM(unsigned int, const FlashTool_Connect_Arg *connect_arg, FLASHTOOL_API_HANDLE_T *h, int *p_stopflag, _BOOL)
{
    if(h) *h=nullptr;
#if defined(__APPLE__)
    static const char *pids[] = {"0003", "2000", "2001", "6000", "F200",
                                 "D1E9", "D1E2", "D1EC", "D1DD"};
    USBID ids[sizeof(pids) / sizeof(pids[0])];
    for (size_t i = 0; i < sizeof(pids) / sizeof(pids[0]); ++i) {
        ids[i].usb_vid = "0E8D";
        ids[i].usb_pid = pids[i];
        ids[i].guid_type = "";
    }
    USBScanArg arg;
    arg.p_usb_id_set = ids;
    arg.ports = sizeof(pids) / sizeof(pids[0]);
    arg.time_out = 3000;
    USBScanResult result = {};
    result.p_stop_flag = p_stopflag;
    if (FindUSBDevice(&arg, &result, false)) {
        return FlashTool_Connect_BROM_ByName(result.p_symbolic_name, connect_arg, h, p_stopflag, _TRUE);
    }
#endif
    return fail_operation("No MTK device found (BROM)");
}
int FlashTool_Connect_BROM_ByName(const char *name, const FlashTool_Connect_Arg *connect_arg, FLASHTOOL_API_HANDLE_T *h, int *p_stopflag, _BOOL)
{
    if(h) *h=nullptr;
#if defined(__APPLE__)
    if (name && *name) {
        char error[256] = {0};
        if (connect_arg)
            spft_usb_set_serial_baudrate(connect_arg->m_boot_arg.m_baudrate);
        // IOKit can publish the IOService path a few hundred milliseconds
        // before IOUSBHostObject can be created for the newly enumerated
        // preloader.  Retry as the live handshake probe does, otherwise the
        // first click after a hot ADB reboot fails with
        // "Failed to create IOUSBHostObject.".
        SpftUsbHandle *usb = nullptr;
        for (int attempt = 0; attempt < 100 && !usb; ++attempt) {
            if (p_stopflag && *p_stopflag)
                return fail_operation("Operation cancelled");
            usb = spft_usb_open(name, error, sizeof(error));
            if (!usb)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (usb) {
            if (spft_brom_handshake(usb, 3) == 0) {
                FLASHTOOL_API_HANDLE_T handle = new FLASHTOOL_API_HANDLE();
                handle->connected = true;
                handle->bootrom_connected = true;
                handle->port_name = name;
                handle->usb_handle = usb;
                handle->dl_handle = connect_arg ? connect_arg->m_p_dl_handle : nullptr;
                handle->stop_flag_ptr = p_stopflag;
                if (h) *h = handle; else delete handle;
                return S_DONE;
            }
            spft_usb_close(usb);
            char message[640];
            const char *detail = spft_brom_last_handshake_error();
            std::snprintf(message, sizeof(message), "BROM handshake failed: %s",
                          (detail && detail[0]) ? detail : "(no detail)");
            return fail_operation(message);
        }
        return fail_operation(error[0] ? error : "cannot open USB device");
    }
#endif
    return fail_operation("No MTK device found (BROM)");
}
int FlashTool_Connect_BROM_Ex(COM_PORT_HANDLE *p_com_port, const FlashTool_Connect_Arg *p_arg,
                              FLASHTOOL_API_HANDLE_T *p_ft_handle, int *p_stopflag,
                              _BOOL bCheckScatter)
{
    // v1's BROM connect path does not use the COM_PORT_HANDLE: BROM devices
    // are discovered through the USB scan.  Keep that behaviour on macOS.
    (void)p_com_port;
    return FlashTool_Connect_BROM(0, p_arg, p_ft_handle, p_stopflag,
                                  bCheckScatter);
}
int FlashTool_Connect_BROM_ByhCOM(HANDLE hCOM, const FlashTool_Connect_Arg *p_arg,
                                  FLASHTOOL_API_HANDLE_T *p_ft_handle,
                                  int *p_stopflag, _BOOL bCheckScatter)
{
    COM_PORT_HANDLE com = {};
    com.type = COM_TYPE_HANDLE;
    com.handle = hCOM;
    return FlashTool_Connect_BROM_Ex(&com, p_arg, p_ft_handle, p_stopflag,
                                     bCheckScatter);
}
int FlashTool_Connect_Download_DA(const FlashTool_Connect_Arg *arg, FLASHTOOL_API_HANDLE_T *p_ft_handle, FlashTool_Connect_Result *result, int *stop_flag, _BOOL)
{
    if (result) std::memset(result, 0, sizeof(*result));
#if defined(__APPLE__)
    if (!p_ft_handle || !*p_ft_handle)
        return fail_operation("BROM connection is not available");
    if (stop_flag && *stop_flag)
        return fail_operation("Operation cancelled");
    FLASHTOOL_API_HANDLE_T handle = *p_ft_handle;
    if (!arg)
        return fail_operation("Missing connection arguments");
    handle->dl_handle = arg->m_p_dl_handle;
    handle->stop_flag_ptr = stop_flag;
    SpftUsbHandle *usb = static_cast<SpftUsbHandle *>(handle->usb_handle);
    if (!usb)
        return fail_operation("USB device is not open");
    DA_HANDLE *da = arg->m_boot_arg.m_da_handle;
    if (!da || !da->loaded || da->data.empty())
        return fail_operation("Download-Agent (DA) file is not loaded");

    std::vector<spft::DaRecord> records;
    if (!spft::ParseDaLoader(da->data, &records) || records.empty())
        return fail_operation("Invalid DA loader file");

    uint16_t hw_code = 0, hw_version = 0;
    if (spft_brom_get_hw_code(usb, &hw_code, &hw_version) != 0)
        return fail_operation("GET_HW_CODE failed");
    uint16_t hw_sub_code = 0, sw_version = 0;
    if (spft_brom_get_hw_sw_ver(usb, &hw_sub_code, &hw_version, &sw_version) != 0)
        return fail_operation("GET_HW_SW_VER failed");

    const spft::DaRecord *record =
        spft::SelectDaRecord(records, hw_code, hw_version, sw_version);
    if (!record)
        return fail_operation("No matching DA record for this chip");
    if (record->regions.size() < 2)
        return fail_operation("DA loader has no stage-1 region");
    const spft::DaRegion &da1 = record->regions[1];
    if (da1.len == 0 || (uint64_t)da1.buf + da1.len > (uint64_t)da->data.size())
        return fail_operation("Invalid DA stage-1 range in loader");
    if (stop_flag && *stop_flag)
        return fail_operation("Operation cancelled");

    auto sla_challenge_bridge = [](void *usr_arg, const unsigned char *challenge,
                                   unsigned int challenge_len,
                                   unsigned char **response,
                                   unsigned int *response_len) -> int {
        return SLA_Challenge(usr_arg, challenge, challenge_len, response,
                             response_len);
    };
    auto sla_end_bridge = [](void *usr_arg, unsigned char *response) -> int {
        return SLA_Challenge_END(usr_arg, response);
    };
    int ret = spft_brom_send_da(usb, da1.start_addr, da->data.data() + da1.buf,
                                da1.len, da1.sig_len, hw_code,
                                sla_challenge_bridge, nullptr, sla_end_bridge);
    if (ret != 0) {
        if (ret == -42)
            return fail_operation("SLA authentication failed for DA stage 1");
        return fail_operation("Failed to upload DA stage 1");
    }
    if (spft_brom_jump_da(usb, da1.start_addr) != 0)
        return fail_operation("DA stage 1 jump failed");
    handle->bootrom_connected = false;

    uint32_t log_level = 1;
    if (arg->m_da_log_level >= DA_LOG_LEVEL_TRACE &&
        arg->m_da_log_level <= DA_LOG_LEVEL_FATAL)
        log_level = (uint32_t)arg->m_da_log_level;
    ret = spft_brom_da_sync(usb, log_level, 1);
    if (ret != 0)
        return fail_operation("XFlash DA sync/setup failed after jump");

    if (record->regions.size() < 3)
        return fail_operation("DA loader has no stage-2 region");
    const spft::DaRegion &da2 = record->regions[2];
    if (da2.len == 0 || (uint64_t)da2.buf + da2.len > (uint64_t)da->data.size())
        return fail_operation("Invalid DA stage-2 range in loader");
    if (da2.sig_len > da2.len)
        return fail_operation("Invalid DA stage-2 signature length");
    // The DA2 region in the loader record includes its trailing signature.
    // mtkclient strips it before BOOT_TO (da2[:-da2sig_len]) and the XFlash
    // loader expects the same payload length in the <addr,len> parameter.
    const uint32_t da2_boot_len = da2.len - da2.sig_len;
    if (da2_boot_len == 0)
        return fail_operation("Invalid DA stage-2 data length");

    // These two settings mirror mtkclient's upload_da() before stage 2.
    spft_brom_set_reset_key(usb, 0x68);
    spft_brom_set_checksum_level(usb, 0);

    // When the first-stage DA was entered from BROM, XFlash needs the EMI
    // (DRAM setup) blob from the preloader before DA2 can be loaded.
    char agent[32] = {0};
    if (spft_brom_get_connection_agent(usb, agent, sizeof(agent), nullptr) == 0 &&
        std::strncmp(agent, "brom", 4) == 0) {
        std::vector<unsigned char> emi;
        DL_HANDLE_T dl = arg->m_p_dl_handle;
        if (dl) {
            for (size_t i = 0; i < dl->roms.size() && emi.empty(); ++i) {
                ROM_INFO &rom = dl->roms[i];
                if (!std::strstr(rom.name, "preloader") &&
                    !std::strstr(rom.name, "Preloader"))
                    continue;
                if (!rom.filepath[0])
                    continue;
                std::ifstream in(rom.filepath, std::ios::binary);
                if (!in)
                    continue;
                std::vector<unsigned char> preloader((size_t)rom.filesize);
                if (!preloader.empty() &&
                    !in.read((char *)preloader.data(),
                             (std::streamsize)preloader.size()))
                    continue;
                emi = spft_extract_preloader_emi(preloader);
            }
        }
        if (!emi.empty() &&
            spft_brom_init_ext_ram(usb, emi.data(), emi.size()) != 0)
            return fail_operation("XFlash INIT_EXT_RAM failed");
    }

    int boot_ret = spft_brom_boot_to(usb, da2.start_addr,
                                     da->data.data() + da2.buf, da2_boot_len);
    if (boot_ret != 0) {
        char boot_message[128];
        std::snprintf(boot_message, sizeof(boot_message),
                      "Failed to upload and boot XFlash DA stage 2 (rc=%d)",
                      boot_ret);
        return fail_operation(boot_message);
    }

    // 5.2404 FlashtoollibEx sequence immediately after the stage-2 DA
    // starts: a DEVICE_CTRL 0x02000C transaction, GET_DEV_FW_INFO, then
    // GET_SLA_STATUS.  The capture queries firmware info before SLA status
    // and sends the four-byte "SLA\0" payload when SLA is not enabled.
    if (spft_brom_post_boot_ctrl(usb) != 0)
        return fail_operation("XFlash post-boot DEVICE_CTRL 0x02000C failed");
    unsigned char challenge[16] = {0};
    if (spft_brom_get_dev_fw_info(usb, challenge) != 0)
        return fail_operation("DA stage 2: GET_DEV_FW_INFO failed");
    uint32_t sla_enabled = 0;
    const int sla_rc = spft_brom_get_sla_status(usb, &sla_enabled);
    if (sla_rc != 0)
        return fail_operation("DA stage 2: GET_SLA_STATUS failed");
    if (sla_enabled != 0) {
        // DA stage-2 SLA authentication, as implemented by mtkclient: read
        // GET_DEV_FW_INFO, sign bytes [4..20) with the fixed DA OAEP key,
        // and submit the 256-byte signature through SET_REMOTE_SEC_POLICY.
        unsigned char *signature = nullptr;
        unsigned int signature_len = 0;
        if (DA_SLA_Challenge(nullptr, challenge, sizeof(challenge),
                             &signature, &signature_len) != 0 ||
            !signature || signature_len != 256) {
            DA_SLA_Challenge_END(nullptr, signature);
            return fail_operation("DA stage 2 SLA: challenge signing failed");
        }
        int policy_ret = spft_brom_set_remote_sec_policy(
            usb, signature, signature_len);
        DA_SLA_Challenge_END(nullptr, signature);
        if (policy_ret != 0)
            return fail_operation("DA stage 2 SLA: SET_REMOTE_SEC_POLICY was rejected");
    } else {
        static const unsigned char sla_word[4] = {'S', 'L', 'A', 0};
        if (spft_brom_set_remote_sec_policy(usb, sla_word, 4) != 0)
            return fail_operation("DA stage 2: SET_REMOTE_SEC_POLICY(SLA) failed");
    }

    DA_REPORT_T report{};
    // Zero-initialization equals S_DONE, so absent storage types must be
    // marked failed explicitly.  With both m_nand_ret and m_emmc_ret left at
    // zero, CStorHelper picked the NAND branch first (size 0) and Firmware
    // Upgrade's validate_storage rejected every format address.
    report.m_nor_ret = S_UNDEFINED_ERROR;
    report.m_nand_ret = S_UNDEFINED_ERROR;
    report.m_emmc_ret = S_UNDEFINED_ERROR;
    report.m_sdmmc_ret = S_UNDEFINED_ERROR;
    report.m_ufs_ret = S_UNDEFINED_ERROR;
    report.m_bbchip_type = UNKNOWN_BBCHIP_TYPE;
    report.m_bbchip_hw_code = hw_code;
    report.m_bbchip_hw_ver = hw_version;
    report.m_bbchip_sw_ver = sw_version;
    uint16_t chip_id[5] = {0};
    if (spft_brom_get_chip_id(usb, chip_id) == 0) {
        report.m_bbchip_hw_code = chip_id[0];
        report.m_bbchip_hw_ver = chip_id[2];
        report.m_bbchip_sw_ver = chip_id[3];
    }
    if (report.m_bbchip_hw_code) {
        std::snprintf(report.m_bbchip_name, sizeof(report.m_bbchip_name),
                      "MT%04X", (unsigned)report.m_bbchip_hw_code);
    }
    char text[64] = {0};
    if (spft_brom_get_da_version(usb, text, sizeof(text), nullptr) == 0) {
        const char *p = text;
        while (*p && (*p < '0' || *p > '9')) ++p;
        unsigned major = 0, minor = 0;
        while (*p >= '0' && *p <= '9') {
            major = major * 10u + (unsigned)(*p - '0');
            ++p;
        }
        if (*p == '.') {
            ++p;
            while (*p >= '0' && *p <= '9') {
                minor = minor * 10u + (unsigned)(*p - '0');
                ++p;
            }
        }
        report.m_da_major_ver = (unsigned char)major;
        report.m_da_minor_ver = (unsigned char)minor;
    }

    uint32_t emmc_type = 0, emmc_block_size = 0;
    uint64_t emmc_sizes[8] = {0}, emmc_fwver = 0;
    uint32_t emmc_cid[4] = {0};
    if (spft_brom_get_emmc_info(usb, &emmc_type, &emmc_block_size,
                                emmc_sizes, emmc_cid, &emmc_fwver) == 0 &&
        emmc_type != 0) {
        report.m_emmc_ret = S_DONE;
        report.m_emmc_boot1_size = emmc_sizes[0];
        report.m_emmc_boot2_size = emmc_sizes[1];
        report.m_emmc_rpmb_size = emmc_sizes[2];
        report.m_emmc_gp1_size = emmc_sizes[3];
        report.m_emmc_gp2_size = emmc_sizes[4];
        report.m_emmc_gp3_size = emmc_sizes[5];
        report.m_emmc_gp4_size = emmc_sizes[6];
        report.m_emmc_ua_size = emmc_sizes[7];
        for (int i = 0; i < 4; ++i)
            report.m_emmc_cid[i] = emmc_cid[i];
        std::memcpy(report.m_emmc_fwver, &emmc_fwver, sizeof(emmc_fwver));
    }
    uint32_t ufs_type = 0;
    uint64_t ufs_sizes[3] = {0};
    uint32_t ufs_cid[4] = {0};
    if (spft_brom_get_ufs_info(usb, &ufs_type, ufs_sizes, ufs_cid) == 0 &&
        ufs_type != 0) {
        report.m_ufs_ret = S_DONE;
        report.m_ufs_lu2_size = ufs_sizes[0];
        report.m_ufs_lu1_size = ufs_sizes[1];
        report.m_ufs_lu0_size = ufs_sizes[2];
        for (int i = 0; i < 4; ++i)
            report.m_ufs_cid[i] = ufs_cid[i];
    }
    uint32_t nand_type = 0, nand_page_size = 0, nand_block_size = 0;
    uint32_t nand_spare_size = 0;
    uint8_t nand_bmt = 0;
    uint64_t nand_total_size = 0, nand_available_size = 0;
    uint8_t nand_id[12] = {0};
    if (spft_brom_get_nand_info(usb, &nand_type, &nand_page_size,
                                &nand_block_size, &nand_spare_size,
                                &nand_total_size, &nand_available_size,
                                &nand_bmt, nand_id) == 0 &&
        nand_type != 0) {
        report.m_nand_ret = S_DONE;
        report.m_nand_flash_size = nand_total_size;
        report.m_nand_pagesize = (unsigned short)nand_page_size;
        report.m_nand_sparesize = (unsigned short)nand_spare_size;
        if (nand_page_size)
            report.m_nand_pages_per_block =
                (unsigned short)(nand_block_size / nand_page_size);
        report.m_nand_bmt_exist = (unsigned char)nand_bmt;
        report.m_nand_flash_id =
            (unsigned short)((nand_id[0] << 8) | nand_id[1]);
        report.m_nand_id_count = 12;
        for (int i = 0; i < 12; ++i)
            report.m_nand_flash_dev_code[i] = nand_id[i];
    }
    uint32_t nor_type = 0, nor_page_size = 0;
    uint64_t nor_available_size = 0;
    if (spft_brom_get_nor_info(usb, &nor_type, &nor_page_size,
                               &nor_available_size) == 0 &&
        nor_type != 0) {
        report.m_nor_ret = S_DONE;
        report.m_nor_flash_size = (unsigned int)nor_available_size;
    }
    uint32_t sram_type = 0, dram_type = 0;
    uint64_t sram_base = 0, sram_size = 0, dram_base = 0, dram_size = 0;
    if (spft_brom_get_ram_info(usb, &sram_type, &sram_base, &sram_size,
                               &dram_type, &dram_base, &dram_size) == 0) {
        report.m_int_sram_ret = S_DONE;
        report.m_int_sram_size = (unsigned int)sram_size;
        report.m_ext_ram_ret = S_DONE;
        report.m_ext_ram_size = dram_size;
        report.m_ext_ram_type =
            (dram_type < (uint32_t)HW_RAM_TYPE_END)
                ? (HW_RAMType_E)dram_type
                : HW_RAM_UNKNOWN;
    } else {
        // A zero-initialized report would read as S_DONE and make the UI claim
        // that RAM was detected.  Mark the missing queries explicitly so the
        // memory-test command can fall back to FlashTool_EnableDRAM.
        report.m_int_sram_ret = S_DA_INT_RAM_ERROR;
        report.m_ext_ram_ret = S_DA_RAM_ERROR;
    }
    // Capture tail immediately before the PGPT/FORMAT pre-download sequence:
    // DEVICE_CTRL 0x040008, two 0x04000B (USB speed) queries and 0x080007.
    (void)spft_brom_device_ctrl_query(usb, 0x040008u);
    (void)spft_brom_device_ctrl_query(usb, 0x04000Bu);
    (void)spft_brom_device_ctrl_query(usb, 0x04000Bu);
    if (spft_brom_device_ctrl_no_payload(usb, 0x080007u) != 0)
        return fail_operation("XFlash post-boot DEVICE_CTRL 0x080007 failed");

    handle->da_report = report;
    if (result)
        result->m_da_report = report;

    handle->connected = true;
    g_last_error.clear();
    return S_DONE;
#else
    (void)p_ft_handle;
    (void)stop_flag;
    return fail_operation("No MTK device found (DA)");
#endif
}

int FlashTool_Connect_Download_InitDA(const FlashTool_Connect_Arg *p_arg,
                                       FLASHTOOL_API_HANDLE_T *p_ft_handle,
                                       FlashTool_Connect_Result *p_result,
                                       int *p_stopflag,
                                       _BOOL bCheckScatter)
{
    // v1 splits DA bring-up into InitDA (prepare/upload DA1 and open the DA
    // command channel) and LoopDA (finish detection/reporting).  The port's
    // transport implementation already performs the complete sequence inside
    // Connect_Download_DA, so expose the same work through the staged API.
    // LoopDA below is the corresponding idempotent completion stage.
    return FlashTool_Connect_Download_DA(p_arg, p_ft_handle, p_result,
                                         p_stopflag, bCheckScatter);
}

int FlashTool_Connect_Download_LoopDA(const FlashTool_Connect_Arg *p_arg,
                                       FLASHTOOL_API_HANDLE_T *p_ft_handle,
                                       FlashTool_Connect_Result *p_result,
                                       int *p_stopflag)
{
    (void)p_arg;
    if (!p_ft_handle || !*p_ft_handle)
        return 0x3EA;
    if (p_stopflag && *p_stopflag)
        return fail_operation("Operation cancelled");
    FLASHTOOL_API_HANDLE_T handle = *p_ft_handle;
    if (!handle->connected)
        return fail_operation("Download DA is not initialized");
    if (p_result)
        p_result->m_da_report = handle->da_report;
    return S_DONE;
}

static int spft_connect_finish(FLASHTOOL_API_HANDLE_T *p_ft_handle,
                               const FlashTool_Connect_Arg *p_arg,
                               FlashTool_Connect_Result *p_result,
                               int *p_stopflag, _BOOL bCheckScatter)
{
    // The 5.1720 frontend performs the same two stages explicitly:
    // Connect_BROM() produces a boot-ROM handle and Connect_Download_DA()
    // downloads/jumps DA1, boots DA2 and fills the report.  The legacy
    // top-level FlashTool_Connect API chains exactly those two stages.
    int rc = FlashTool_Connect_Download_DA(p_arg, p_ft_handle, p_result,
                                            p_stopflag, bCheckScatter);
    if (rc != S_DONE)
        FlashTool_Disconnect(p_ft_handle);
    return rc;
}

int FlashTool_Connect(unsigned char com_port, const FlashTool_Connect_Arg *p_arg,
                      FlashTool_Connect_Result *p_result,
                      const ExternalMemoryConfig *p_external_memory_config,
                      int *p_stopflag, FLASHTOOL_API_HANDLE_T *p_ft_handle,
                      _BOOL bCheckScatter)
{
    (void)p_external_memory_config;
    if (!p_ft_handle)
        return fail_operation("Missing FlashTool handle output");
    FLASHTOOL_API_HANDLE_T handle = nullptr;
    int rc = FlashTool_Connect_BROM(com_port, p_arg, &handle, p_stopflag,
                                    bCheckScatter);
    if (rc != S_DONE)
        return rc;
    *p_ft_handle = handle;
    return spft_connect_finish(p_ft_handle, p_arg, p_result, p_stopflag,
                               bCheckScatter);
}

int FlashTool_Connect_ByName(const char *name, const FlashTool_Connect_Arg *p_arg,
                             FlashTool_Connect_Result *p_result,
                             const ExternalMemoryConfig *p_external_memory_config,
                             int *p_stopflag, FLASHTOOL_API_HANDLE_T *p_ft_handle,
                             _BOOL bCheckScatter)
{
    (void)p_external_memory_config;
    if (!p_ft_handle)
        return fail_operation("Missing FlashTool handle output");
    FLASHTOOL_API_HANDLE_T handle = nullptr;
    int rc = FlashTool_Connect_BROM_ByName(name, p_arg, &handle, p_stopflag,
                                           bCheckScatter);
    if (rc != S_DONE)
        return rc;
    *p_ft_handle = handle;
    return spft_connect_finish(p_ft_handle, p_arg, p_result, p_stopflag,
                               bCheckScatter);
}

int FlashTool_Connect_Ex(COM_PORT_HANDLE *p_com_port,
                         const FlashTool_Connect_Arg *p_arg,
                         FlashTool_Connect_Result *p_result,
                         const ExternalMemoryConfig *p_external_memory_config,
                         int *p_stopflag, FLASHTOOL_API_HANDLE_T *p_ft_handle,
                         _BOOL bCheckScatter)
{
    if (!p_com_port)
        return fail_operation("Missing COM port description");
    if (p_com_port->type == COM_TYPE_NAME)
        return FlashTool_Connect_ByName(p_com_port->name, p_arg, p_result,
                                        p_external_memory_config, p_stopflag,
                                        p_ft_handle, bCheckScatter);
    if (p_com_port->type == COM_TYPE_NUM)
        return FlashTool_Connect((unsigned char)p_com_port->number, p_arg,
                                 p_result, p_external_memory_config, p_stopflag,
                                 p_ft_handle, bCheckScatter);
    return fail_operation("COM port handles are not supported on macOS");
}
int FlashTool_Connect_ByhCOM(HANDLE hCOM, const FlashTool_Connect_Arg *p_arg,
                             FlashTool_Connect_Result *p_result,
                             const ExternalMemoryConfig *p_external_memory_config,
                             int *p_stopflag, FLASHTOOL_API_HANDLE_T *p_ft_handle,
                             _BOOL bCheckScatter)
{
    COM_PORT_HANDLE com = {};
    com.type = COM_TYPE_HANDLE;
    com.handle = hCOM;
    return FlashTool_Connect_Ex(&com, p_arg, p_result,
                                p_external_memory_config, p_stopflag,
                                p_ft_handle, bCheckScatter);
}
int FlashTool_Setup_API_Handle(const char *name,
                               const FlashTool_Connect_Arg *p_arg,
                               FLASHTOOL_API_HANDLE_T *p_ft_handle,
                               int *p_stopflag)
{
    // v1 exported helper used by the adapter front-end: allocate the opaque
    // handle and retain the argument's DL_HANDLE/stop flag before a separate
    // connect stage.  It does not touch USB and clears p_ft_handle first.
    if (!p_arg || !p_ft_handle)
        return 0x3EA;
    *p_ft_handle = nullptr;
    FLASHTOOL_API_HANDLE_T handle =
        new (std::nothrow) FLASHTOOL_API_HANDLE();
    if (!handle)
        return 0x3F4;
    handle->dl_handle = p_arg->m_p_dl_handle;
    handle->stop_flag_ptr = p_stopflag;
    if (name)
        handle->port_name = name;
    *p_ft_handle = handle;
    return S_DONE;
}
int FlashTool_Disconnect(FLASHTOOL_API_HANDLE_T *h)
{
    if(h && *h) {
#if defined(__APPLE__)
        if ((*h)->usb_handle) spft_usb_close((SpftUsbHandle *)(*h)->usb_handle);
#endif
        delete *h;
        *h=nullptr;
    }
    return S_DONE;
}
int FlashTool_Disconnect_BROM(FLASHTOOL_API_HANDLE_T *h) { return FlashTool_Disconnect(h); }
int FlashTool_CloseComport(FLASHTOOL_API_HANDLE_T h)
{
    if (!h) return S_INVALID_ARGUMENTS;
    if (h->usb_handle) {
        spft_usb_close(static_cast<SpftUsbHandle *>(h->usb_handle));
        h->usb_handle = nullptr;
    }
    h->connected = false;
    h->pl_challenge_enabled = false;
    // v1 closes only the COM transport; the FlashTool handle stays alive so
    // callers can reopen it with ChangeCOM_Ex.
    return S_DONE;
}
static uint32_t readback_storage_code(HW_StorageType_E storage);

#if defined(__APPLE__)
namespace {
// Android sparse images carry a 28-byte header and then a sequence of chunks.
// SP Flash Tool 5.2404 expands these before writing (the Windows library
// checks the same 0xED26FF3A magic and has a dedicated sparse read path).
// Flashing the sparse container itself makes a successfully written super /
// userdata partition unbootable, so do the expansion here for every image.
static uint16_t read_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

struct DownloadImageSize {
    U64 size;
    bool sparse;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t total_chunks;
};

static bool read_sparse_header(const unsigned char *p, size_t available,
                               DownloadImageSize &out)
{
    if (available < 28 || read_le32(p) != 0xED26FF3Au)
        return false;
    const uint16_t major = read_le16(p + 4);
    const uint16_t file_header_size = read_le16(p + 8);
    const uint16_t chunk_header_size = read_le16(p + 10);
    const uint32_t block_size = read_le32(p + 12);
    const uint32_t total_blocks = read_le32(p + 16);
    const uint32_t total_chunks = read_le32(p + 20);
    if (major != 1 || file_header_size < 28 || chunk_header_size < 12 ||
        block_size == 0) {
        g_last_error = "Invalid Android sparse image header";
        return false;
    }
    const uint64_t expanded = (uint64_t)block_size * total_blocks;
    if (expanded > (uint64_t)(size_t)-1) {
        g_last_error = "Android sparse image is too large";
        return false;
    }
    out.size = expanded;
    out.sparse = true;
    out.block_size = block_size;
    out.total_blocks = total_blocks;
    out.total_chunks = total_chunks;
    return true;
}

static bool expand_android_sparse(std::vector<unsigned char> &data,
                                  U64 &expanded_size)
{
    DownloadImageSize hdr{};
    if (!read_sparse_header(data.data(), data.size(), hdr))
        return false;
    const uint16_t file_header_size = read_le16(data.data() + 8);
    const uint16_t chunk_header_size = read_le16(data.data() + 10);
    const uint64_t out_size = hdr.size;
    std::vector<unsigned char> out;
    try {
        out.assign((size_t)out_size, 0);
    } catch (const std::bad_alloc &) {
        g_last_error = "Not enough memory to expand Android sparse image";
        return false;
    }

    size_t src = file_header_size;
    uint64_t dst = 0;
    for (uint32_t i = 0; i < hdr.total_chunks; ++i) {
        if (src > data.size() || data.size() - src < chunk_header_size) {
            g_last_error = "Truncated Android sparse image chunk header";
            return false;
        }
        const uint16_t type = read_le16(data.data() + src);
        const uint32_t blocks = read_le32(data.data() + src + 4);
        // Per the Android sparse format, total_sz includes the chunk header.
        const uint32_t total_size = read_le32(data.data() + src + 8);
        const uint64_t chunk_bytes = (uint64_t)blocks * hdr.block_size;
        if (chunk_bytes > out_size - dst) {
            g_last_error = "Android sparse image chunk exceeds output size";
            return false;
        }
        if (total_size < chunk_header_size ||
            (uint64_t)total_size > (uint64_t)(data.size() - src)) {
            g_last_error = "Truncated Android sparse image chunk data";
            return false;
        }
        const size_t payload = src + chunk_header_size;
        const uint32_t payload_size = total_size - chunk_header_size;
        switch (type) {
        case 0xCAC1: // RAW
            if (chunk_bytes != (uint64_t)payload_size) {
                g_last_error = "Invalid Android sparse RAW chunk length";
                return false;
            }
            std::memcpy(out.data() + dst, data.data() + payload,
                        (size_t)chunk_bytes);
            break;
        case 0xCAC2: { // FILL
            if (payload_size != 4) {
                g_last_error = "Invalid Android sparse FILL chunk length";
                return false;
            }
            const uint32_t fill = read_le32(data.data() + payload);
            for (uint64_t off = 0; off + 4 <= chunk_bytes; off += 4)
                std::memcpy(out.data() + dst + off, &fill, 4);
            for (uint64_t off = chunk_bytes & ~(uint64_t)3; off < chunk_bytes;
                 ++off)
                out[dst + off] = (unsigned char)(fill >> (8 * (off & 3)));
            break;
        }
        case 0xCAC3: // DONT_CARE (already zero filled)
            if (payload_size != 0) {
                g_last_error = "Invalid Android sparse DONT_CARE chunk length";
                return false;
            }
            break;
        case 0xCAC4: // CRC32 chunk (verify if desired, no image data)
            if (blocks != 0 || payload_size != 4) {
                g_last_error = "Invalid Android sparse CRC32 chunk";
                return false;
            }
            break;
        default:
            g_last_error = "Unsupported Android sparse chunk type";
            return false;
        }
        src += total_size;
        dst += chunk_bytes;
    }
    if (dst != out_size) {
        g_last_error = "Android sparse image chunk total does not match header";
        return false;
    }
    data.swap(out);
    expanded_size = out_size;
    return true;
}

static bool get_download_image_size(const ROM_INFO &rom, DownloadImageSize &info)
{
    info.size = (U64)rom.filesize;
    info.sparse = false;
    std::ifstream in(rom.filepath, std::ios::binary);
    if (!in)
        return true; // report the open failure in the download loop
    unsigned char header[28];
    in.read((char *)header, sizeof(header));
    if (in.gcount() == (std::streamsize)sizeof(header) &&
        read_le32(header) == 0xED26FF3Au)
        return read_sparse_header(header, sizeof(header), info);
    return true;
}

struct DownloadFlashProgressContext {
    const FlashTool_Download_Arg *arg;
    U64 total;
    U64 base_done;
    U64 image_size;
    uint64_t transfer_size;
    unsigned int *last_percent;
};

void download_flash_progress(void *opaque, uint64_t written)
{
    DownloadFlashProgressContext *ctx =
        static_cast<DownloadFlashProgressContext *>(opaque);
    if (!ctx || !ctx->transfer_size || !ctx->last_percent)
        return;
    U64 committed = (U64)((unsigned __int128)written * ctx->image_size /
                          ctx->transfer_size);
    if (committed > ctx->image_size)
        committed = ctx->image_size;
    // SP Flash Tool 5.2404 restarts the UI progress bar for every partition
    // (slot_DownloadFlashInit is called for each image), so the percentage is
    // relative to the current image, not to the whole download.
    unsigned int pct = ctx->image_size
        ? (unsigned int)((committed * 100ULL) / ctx->image_size) : 100;
    if (pct > 100)
        pct = 100;
    if (pct == *ctx->last_percent)
        return;
    *ctx->last_percent = pct;
    if (ctx->arg->m_cb_download_flash)
        ctx->arg->m_cb_download_flash((unsigned char)pct, committed,
                                      (U64)ctx->image_size,
                                      ctx->arg->m_cb_download_flash_arg);
}
}
#endif

struct ExFormatRange {
    uint64_t start;
    uint64_t length;
};

static uint64_t ex_read_le64(const unsigned char *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static void ex_write_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void ex_write_le64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        p[i] = (unsigned char)((v >> (8 * i)) & 0xffu);
}

static uint32_t ex_crc32(const unsigned char *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int k = 0; k < 8; ++k) {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xedb88320u;
            else
                crc >>= 1;
        }
    }
    return crc ^ 0xffffffffu;
}

// Build the primary GPT (protective MBR + header + entry array) from the
// backup copy that Ex reads with ReadPartitionTable(usb, "SGPT").  The 5.2404
// capture's SGPT payload is the backup entry array (entry_count * entry_size
// bytes) followed by the backup GPT header.  Ex uses that data to recover a
// missing "major partition table" after legacy DoFormat erased PGPT.
static std::vector<unsigned char> ex_build_primary_gpt_from_sgpt(
    const unsigned char *sgpt, size_t sgpt_size, size_t primary_size)
{
    std::vector<unsigned char> out;
    if (!sgpt || sgpt_size < 512 || primary_size < 1024 + 16384)
        return out;
    const size_t hdr_off = sgpt_size - 512;
    const unsigned char *hdr = sgpt + hdr_off;
    if (std::memcmp(hdr, "EFI PART", 8) != 0 ||
        read_le32(hdr + 8) != 0x00010000u)
        return out;
    const uint32_t hdr_size = read_le32(hdr + 12);
    const uint32_t entry_count = read_le32(hdr + 80);
    const uint32_t entry_size = read_le32(hdr + 84);
    if (hdr_size < 92 || hdr_size > 512 || entry_count == 0 ||
        entry_count > 1024 || entry_size < 128 || entry_size > 512)
        return out;
    const uint64_t entry_bytes64 = (uint64_t)entry_count * entry_size;
    if (entry_bytes64 > hdr_off ||
        (size_t)entry_bytes64 > primary_size - 1024)
        return out;
    const size_t entry_bytes = (size_t)entry_bytes64;

    // The backup header's current LBA is the last LBA of the disk; the
    // primary header is the same header with current=1, alternate=last and
    // entries LBA=2.  The entry array is shared verbatim.
    const uint64_t backup_lba = ex_read_le64(hdr + 24);
    const uint64_t first_usable = ex_read_le64(hdr + 40);
    const uint64_t last_usable = ex_read_le64(hdr + 48);
    if (backup_lba < 2 || first_usable > last_usable ||
        last_usable >= backup_lba)
        return out;
    if (ex_crc32(sgpt, entry_bytes) != read_le32(hdr + 88))
        return out;
    unsigned char hcopy[92];
    std::memcpy(hcopy, hdr, 92);
    std::memset(hcopy + 16, 0, 4);
    if (ex_crc32(hcopy, 92) != read_le32(hdr + 16))
        return out;

    out.assign(primary_size, 0);
    // Protective MBR, matching the 5.2404 capture byte for byte.
    out[446] = 0x00;
    out[447] = 0x00;
    out[448] = 0x00;
    out[449] = 0x00;
    out[450] = 0xee;
    out[451] = 0x00;
    out[452] = 0x00;
    out[453] = 0x00;
    out[454] = 0x01;
    out[455] = 0x00;
    out[456] = 0x00;
    out[457] = 0x00;
    ex_write_le32(&out[458],
                  backup_lba > 0xffffffffull ? 0xffffffffu
                                             : (uint32_t)backup_lba);
    out[510] = 0x55;
    out[511] = 0xaa;

    std::memcpy(&out[512], hdr, 92);
    ex_write_le64(&out[512 + 24], 1);
    ex_write_le64(&out[512 + 32], backup_lba);
    ex_write_le64(&out[512 + 72], 2);
    ex_write_le32(&out[512 + 16], 0);
    ex_write_le32(&out[512 + 16], ex_crc32(&out[512], 92));
    std::memcpy(&out[1024], sgpt, entry_bytes);
    return out;
}

// The scatter file's userdata partition is only a 3 GB placeholder on the
// H506; the device's PGPT expands it to the end of the eMMC user area.  The
// Windows 5.2404 capture accordingly formats the final span up to the last
// LBA in the device PGPT (0xe8bcf8000 on this 64 GB device).
static uint64_t ex_gpt_user_end(const unsigned char *raw, size_t raw_size)
{
    if (!raw || raw_size < 512 + 92)
        return 0;
    const unsigned char *gpt = raw + 512;
    if (std::memcmp(gpt, "EFI PART", 8) != 0)
        return 0;
    const uint32_t entry_count = read_le32(gpt + 80);
    const uint32_t entry_size = read_le32(gpt + 84);
    const uint64_t entry_lba = ex_read_le64(gpt + 72);
    if (!entry_count || entry_count > 1024 || entry_size < 128 ||
        entry_size > 512 || entry_lba == 0 || entry_lba > (1ull << 32))
        return 0;
    const uint64_t entries_offset = entry_lba * 512ull;
    const uint64_t entries_bytes = (uint64_t)entry_count * entry_size;
    if (entries_offset > raw_size || entries_bytes > raw_size - entries_offset)
        return 0;
    bool any = false;
    bool userdata_found = false;
    uint64_t last_lba = 0;
    uint64_t userdata_end_lba = 0;
    for (uint32_t i = 0; i < entry_count; ++i) {
        const unsigned char *e =
            raw + entries_offset + (uint64_t)i * entry_size;
        bool used = false;
        for (int k = 0; k < 16; ++k) {
            if (e[k] != 0) { used = true; break; }
        }
        if (!used)
            continue;
        bool named = false;
        for (int k = 56; k < 128 && k < (int)entry_size; ++k) {
            if (e[k] != 0) { named = true; break; }
        }
        if (!named)
            continue;
        const uint64_t end_lba = ex_read_le64(e + 40);
        if (end_lba > last_lba)
            last_lba = end_lba;
        // The H506 table ends with otp/flashinfo, but the final Ex FORMAT
        // span ends at the "userdata" entry (0xe8bcf8000), not at the max
        // end of every named entry (0xe8f7f8000).  Prefer the entry named
        // "userdata" and keep the old max as a fallback for tables without it.
        static const char kUserdata[] = "userdata";
        const int name_off = 56;
        const int name_chars = (int)(sizeof(kUserdata) - 1);
        bool is_userdata =
            entry_size >= (uint32_t)(name_off + 2 * name_chars + 2);
        for (int k = 0; is_userdata && k < name_chars; ++k) {
            if (e[name_off + 2 * k] != (unsigned char)kUserdata[k] ||
                e[name_off + 2 * k + 1] != 0)
                is_userdata = false;
        }
        if (is_userdata && e[name_off + 2 * name_chars] != 0)
            is_userdata = false;  // must be a NUL-terminated "userdata"
        if (is_userdata) {
            userdata_found = true;
            userdata_end_lba = end_lba;
        }
        any = true;
    }
    if (!any)
        return 0;
    const uint64_t chosen_lba = userdata_found ? userdata_end_lba : last_lba;
    if (chosen_lba >= (1ull << 32))
        return 0;
    return (chosen_lba + 1) * 512ull;
}

static bool ex_format_partition_excluded(const ROM_INFO &rom)
{
    if (!rom.name[0] || rom.end_addr <= rom.begin_addr || rom.is_reserved)
        return true;
    const int op = (int)rom.operation_type;
    if (op == (int)ROM_OPER_BOOTLOADERS || op == (int)ROM_OPER_PROTECTED ||
        op == (int)ROM_OPER_RESERVED || op == (int)ROM_OPER_BINREGION)
        return true;
    if (rom.rom_type == SV5_BL_BIN)
        return true;
    if (std::strcmp(rom.name, "pgpt") == 0 ||
        std::strcmp(rom.name, "sgpt") == 0)
        return true;
    return false;
}

static std::vector<ExFormatRange>
ex_build_format_ranges(const DL_HANDLE_T dl, uint64_t device_user_end)
{
    std::vector<const ROM_INFO *> sorted;
    for (const ROM_INFO &rom : dl->roms) {
        if (!ex_format_partition_excluded(rom))
            sorted.push_back(&rom);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const ROM_INFO *a, const ROM_INFO *b) {
                  return a->begin_addr < b->begin_addr;
              });
    std::vector<ExFormatRange> ranges;
    bool open = false;
    bool has_userdata = false;
    uint64_t start = 0, end = 0;
    auto flush_ex_range = [&]() {
        if (!open)
            return;
        if (has_userdata && device_user_end > end)
            end = device_user_end;
        ranges.push_back({start, end - start});
        open = false;
    };
    for (const ROM_INFO *rom : sorted) {
        // Ex merges the scatter partition layout spans, not the image file
        // lengths.  ScatterParser stores begin + filesize - 1 in end_addr
        // once the file exists, which would split the six 5.2404 FORMAT
        // spans from the capture into many image-sized pieces.
        const uint64_t rom_end =
            rom->partition_size ? rom->begin_addr + rom->partition_size
                                : rom->end_addr;
        if (!open || rom->begin_addr > end) {
            flush_ex_range();
            start = rom->begin_addr;
            end = rom_end;
            has_userdata = false;
            open = true;
        } else if (rom_end > end) {
            end = rom_end;
        }
        if (std::strcmp(rom->name, "userdata") == 0)
            has_userdata = true;
    }
    flush_ex_range();
    std::sort(ranges.begin(), ranges.end(),
              [](const ExFormatRange &a, const ExFormatRange &b) {
                  return a.start > b.start;
              });
    return ranges;
}

// Reproduce the 5.2404 FlashtoollibEx pre-download sequence recovered from
// the H506 Windows USB capture (all addresses/arguments verified by frame):
// four PGPT reads, FORMAT spans in descending address order, then SGPT/PGPT
// refreshes.  DOWNLOAD itself follows and is handled per image below.
static int g_ex_preformat_rc = 0;

// Firmware Upgrade's DoFormat runs before Ex's pre-download sequence and its
// merged span starts at address 0, which erases PGPT.  The next pre-format
// PGPT read then fails to parse (build84 step=50).  FlashtoollibEx regenerates
// and re-downloads the major partition table when it is missing; on macOS we
// snapshot the still-valid PGPT right before such a FORMAT and write it back
// from spft_ex_preformat.
static std::vector<unsigned char> g_ex_preformat_saved_pgpt;

// Persist the snapshot so that it also survives an application restart: after
// the Format page's "Format whole flash" the on-device PGPT and SGPT are both
// zero, so the next Firmware Upgrade has no valid table left to read.
static std::vector<std::string> ex_pgpt_snapshot_paths()
{
    std::vector<std::string> paths;
    const char *home = std::getenv("HOME");
    if (home && *home)
        paths.push_back(std::string(home) +
                        "/Library/Application Support/SP Flash Tool/"
                        "pgpt_snapshot.bin");
    paths.push_back("/tmp/spft_pgpt_snapshot.bin");
    return paths;
}

static bool ex_load_pgpt_snapshot_from_disk()
{
    for (const std::string &path : ex_pgpt_snapshot_paths()) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in)
            continue;
        const std::streamsize size = in.tellg();
        if (size <= 0 || size > 0x40001) {
            LOGD("ex-snapshot: %s size=%lld invalid", path.c_str(),
                 (long long)size);
            continue;
        }
        in.seekg(0, std::ios::beg);
        std::vector<unsigned char> data((size_t)size);
        if (!in.read(reinterpret_cast<char *>(data.data()), size))
            continue;
        const uint64_t user_end = ex_gpt_user_end(data.data(), data.size());
        if (user_end == 0) {
            LOGD("ex-snapshot: %s (%llu bytes) is not a valid PGPT",
                 path.c_str(), (unsigned long long)data.size());
            continue;
        }
        g_ex_preformat_saved_pgpt.swap(data);
        LOGD("ex-snapshot: loaded %llu bytes from %s user_end=0x%llx",
             (unsigned long long)g_ex_preformat_saved_pgpt.size(),
             path.c_str(), (unsigned long long)user_end);
        return true;
    }
    return false;
}

static void ex_store_pgpt_snapshot_to_disk()
{
    for (const std::string &path : ex_pgpt_snapshot_paths()) {
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(path).parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            LOGD("ex-snapshot: cannot write %s", path.c_str());
            continue;
        }
        out.write(
            reinterpret_cast<const char *>(g_ex_preformat_saved_pgpt.data()),
            (std::streamsize)g_ex_preformat_saved_pgpt.size());
        out.close();
        LOGD("ex-snapshot: stored %llu bytes to %s%s",
             (unsigned long long)g_ex_preformat_saved_pgpt.size(),
             path.c_str(), out ? "" : " (write failed)");
    }
}

static void spft_ex_save_pgpt_before_format(SpftUsbHandle *usb)
{
    unsigned char table[0x40001];
    int rc = spft_brom_device_ctrl_query(usb, 0x040009u);
    LOGD("ex-save-pgpt: ctrl(0x040009) rc=%d", rc);
    if (rc != 0)
        return;
    uint32_t w = 0, r = 0;
    rc = spft_brom_get_packet_length(usb, &w, &r);
    LOGD("ex-save-pgpt: get_packet_length rc=%d write=%u read=%u", rc, w, r);
    if (rc != 0)
        return;
    size_t got = 0;
    rc = spft_brom_read_partition_table(usb, "PGPT", table, sizeof(table),
                                        &got);
    LOGD("ex-save-pgpt: read PGPT rc=%d got=%llu", rc,
         (unsigned long long)got);
    if (rc != 0 || got == 0)
        return;
    const uint64_t user_end = ex_gpt_user_end(table, got);
    if (user_end == 0) {
        // The preceding FORMAT already erased the table.  Never replace a
        // still-valid snapshot with an all-zero PGPT read.
        LOGD("ex-save-pgpt: PGPT invalid (user_end=0), keeping previous "
             "snapshot (%llu bytes)",
             (unsigned long long)g_ex_preformat_saved_pgpt.size());
        return;
    }
    g_ex_preformat_saved_pgpt.assign(table, table + got);
    LOGD("ex-save-pgpt: saved %llu bytes user_end=0x%llx",
         (unsigned long long)g_ex_preformat_saved_pgpt.size(),
         (unsigned long long)user_end);
    ex_store_pgpt_snapshot_to_disk();
}

static int spft_ex_preformat(SpftUsbHandle *usb, DL_HANDLE_T dl)
{
    g_ex_preformat_rc = 0;
    std::vector<unsigned char> pgpt;
    unsigned char table[0x40001];
    for (int i = 0; i < 4; ++i) {
        int rc = spft_brom_device_ctrl_query(usb, 0x040009u);
        if (rc != 0) { g_ex_preformat_rc = rc; return 10 + i * 10 + 1; }
        uint32_t w = 0, r = 0;
        rc = spft_brom_get_packet_length(usb, &w, &r);
        if (rc != 0) { g_ex_preformat_rc = rc; return 10 + i * 10 + 2; }
        size_t got = 0;
        rc = spft_brom_read_partition_table(usb, "PGPT", table,
                                            sizeof(table), &got);
        if (rc != 0) { g_ex_preformat_rc = rc; return 10 + i * 10 + 3; }
        if (i == 3)
            pgpt.assign(table, table + got);
    }
    uint64_t device_user_end =
        ex_gpt_user_end(pgpt.empty() ? nullptr : pgpt.data(), pgpt.size());
    if (device_user_end == 0 && g_ex_preformat_saved_pgpt.empty())
        ex_load_pgpt_snapshot_from_disk();
    if (!g_ex_preformat_saved_pgpt.empty() &&
        ex_gpt_user_end(g_ex_preformat_saved_pgpt.data(),
                        g_ex_preformat_saved_pgpt.size()) == 0) {
        LOGD("ex-preformat: discard invalid saved snapshot (%llu bytes)",
             (unsigned long long)g_ex_preformat_saved_pgpt.size());
        g_ex_preformat_saved_pgpt.clear();
    }
    LOGD("ex-preformat: pgpt=%llu parsed_end=0x%llx saved=%llu",
         (unsigned long long)pgpt.size(), (unsigned long long)device_user_end,
         (unsigned long long)g_ex_preformat_saved_pgpt.size());
    if (device_user_end == 0 && !g_ex_preformat_saved_pgpt.empty()) {
        // The GPT was erased by the preceding DoFormat.  Reproduce Ex's
        // "major partition table not exists. re-download it." recovery.
        int rc = spft_brom_download_image(
            usb, "pgpt", g_ex_preformat_saved_pgpt.data(),
            g_ex_preformat_saved_pgpt.size(), nullptr, nullptr);
        LOGD("ex-preformat: restore PGPT rc=%d", rc);
        if (rc != 0) {
            g_ex_preformat_rc = rc;
            return 52;
        }
        pgpt = g_ex_preformat_saved_pgpt;
        device_user_end = ex_gpt_user_end(pgpt.data(), pgpt.size());
        LOGD("ex-preformat: after restore parsed_end=0x%llx",
             (unsigned long long)device_user_end);
    }
    if (device_user_end == 0) {
        // Neither the live PGPT nor the pre-format snapshot is valid (earlier
        // Firmware Upgrade attempts may already have erased the table).  The
        // backup GPT ("SGPT") lives at the end of the eMMC and DoFormat does
        // not touch it; rebuild the primary table from it, like Ex's
        // "major partition table not exists -> generate/download" recovery.
        uint32_t w = 0, r = 0;
        size_t sgot = 0;
        int rc = spft_brom_device_ctrl_query(usb, 0x040009u);
        if (rc == 0)
            rc = spft_brom_get_packet_length(usb, &w, &r);
        if (rc == 0)
            rc = spft_brom_read_partition_table(usb, "SGPT", table,
                                                sizeof(table), &sgot);
        LOGD("ex-preformat: read SGPT rc=%d got=%llu", rc,
             (unsigned long long)sgot);
        std::vector<unsigned char> sgpt;
        if (rc == 0 && sgot > 0)
            sgpt.assign(table, table + sgot);
        size_t pgpt_size = 0x8000;
        for (const ROM_INFO &rom : dl->roms) {
            if (std::strcmp(rom.name, "pgpt") == 0 &&
                rom.partition_size != 0) {
                pgpt_size = (size_t)rom.partition_size;
                break;
            }
        }
        std::vector<unsigned char> rebuilt =
            ex_build_primary_gpt_from_sgpt(sgpt.data(), sgpt.size(),
                                           pgpt_size);
        LOGD("ex-preformat: rebuilt PGPT bytes=%llu",
             (unsigned long long)rebuilt.size());
        if (!rebuilt.empty()) {
            rc = spft_brom_download_image(usb, "pgpt", rebuilt.data(),
                                          rebuilt.size(), nullptr, nullptr);
            LOGD("ex-preformat: write rebuilt PGPT rc=%d", rc);
            if (rc == 0) {
                pgpt = rebuilt;
                device_user_end =
                    ex_gpt_user_end(pgpt.data(), pgpt.size());
                LOGD("ex-preformat: after SGPT rebuild parsed_end=0x%llx",
                     (unsigned long long)device_user_end);
            }
        }
    }
    if (device_user_end != 0)
        g_ex_preformat_saved_pgpt.clear();
    if (device_user_end == 0)
        return 50;
    std::vector<ExFormatRange> ranges =
        ex_build_format_ranges(dl, device_user_end);
    if (ranges.empty())
        return 51;
    for (size_t i = 0; i < ranges.size(); ++i) {
        int rc = spft_brom_format_begin(usb);
        if (rc != 0) { g_ex_preformat_rc = rc; return 60 + (int)i * 10 + 1; }
        rc = spft_brom_format(usb, 1, 8, ranges[i].start,
                              ranges[i].length, 0);
        if (rc != 0) { g_ex_preformat_rc = rc; return 60 + (int)i * 10 + 2; }
    }
    // Post-format table refresh sequence from the capture.
    for (int i = 0; i < 2; ++i) {
        if (spft_brom_device_ctrl_query(usb, 0x040009u) != 0)
            return 80 + i;
    }
    uint32_t w = 0, r = 0;
    if (spft_brom_get_packet_length(usb, &w, &r) != 0)
        return 82;
    size_t got = 0;
    if (spft_brom_read_partition_table(usb, "SGPT", table,
                                       sizeof(table), &got) != 0)
        return 83;
    if (spft_brom_device_ctrl_query(usb, 0x040009u) != 0)
        return 84;
    if (spft_brom_get_packet_length(usb, &w, &r) != 0)
        return 85;
    if (spft_brom_read_partition_table(usb, "PGPT", table,
                                       sizeof(table), &got) != 0)
        return 86;
    return 0;
}

static int spft_ex_download_images(FLASHTOOL_API_HANDLE_T ft_handle,
                                   const FlashTool_Download_Arg *arg,
                                   DL_HANDLE_T dl)
{
    SpftUsbHandle *usb = (SpftUsbHandle *)ft_handle->usb_handle;
    if (arg->m_cb_download_flash_init)
        arg->m_cb_download_flash_init(arg->m_cb_download_flash_init_arg);
    {
        int pre = spft_ex_preformat(usb, dl);
        if (pre != 0) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "DA pre-download PGPT/FORMAT sequence failed "
                          "(step=%d, rc=%d, status=0x%X, io=%s)",
                          pre, g_ex_preformat_rc,
                          (unsigned)spft::XFlashLastStatus(),
                          spft::XFlashLastIoError());
            return fail_operation(msg);
        }
    }

    // SP Flash Tool 5.2404's MT6765 path is FlashtoollibEx
    // Cmd.DOWNLOAD (0x010001), keyed only by partition name.  The host does
    // not expand Android sparse images (the Windows capture sends super.img
    // at its original 2,493,484,588-byte file length).
    U64 total = 0;
    for (const ROM_INFO &rom : dl->roms) {
        if (!rom.enable)
            continue;
        if (!rom.filesize) {
            char msg[320];
            std::snprintf(msg, sizeof(msg),
                          "Download image is missing or empty "
                          "(part=%s, path=%s)",
                          rom.name, rom.filepath);
            return fail_operation(msg);
        }
        total += (U64)rom.filesize;
        if (rom.rom_type == SV5_BL_BIN)
            total += (U64)rom.filesize;  // preloader + preloader_backup
    }

    U64 done = 0;
    unsigned int last_percent = 0;
    for (size_t i = 0; i < dl->roms.size(); ++i) {
        ROM_INFO &rom = dl->roms[i];
        if (!rom.enable || !rom.filesize)
            continue;
        if (!rom.filepath[0])
            return fail_operation("Download ROM has an empty path");
        std::ifstream in(rom.filepath, std::ios::binary);
        if (!in)
            return fail_operation("Cannot open a download image");
        std::vector<unsigned char> data((size_t)rom.filesize);
        if (!in.read((char *)data.data(), (std::streamsize)data.size()))
            return fail_operation("Cannot read a download image");

        const std::string name = rom.name;
        g_current_download_partition = name;
        if (arg->m_cb_download_flash_init)
            arg->m_cb_download_flash_init(arg->m_cb_download_flash_init_arg);
        last_percent = 0;
        DownloadFlashProgressContext progress_ctx = {
            arg, total, done, (U64)data.size(), (uint64_t)data.size(),
            &last_percent
        };
        int rc = spft_brom_download_image(
            usb, name.c_str(), data.data(), data.size(),
            download_flash_progress, &progress_ctx);
        if (rc != 0) {
            char msg[384];
            std::snprintf(msg, sizeof(msg),
                          "DA DOWNLOAD(0x010001) failed (rc=%d, status=0x%X, "
                          "part=%s, len=%llu)",
                          rc, (unsigned)spft::XFlashLastStatus(), name.c_str(),
                          (unsigned long long)data.size());
            return fail_operation(msg);
        }
        done += (U64)data.size();

        if (rom.rom_type == SV5_BL_BIN) {
            // Capture order: "preloader" followed by "preloader_backup",
            // each 230048 bytes on H506; this selects BOOT1 then BOOT2.
            const std::string backup_name = name + "_backup";
            g_current_download_partition = backup_name;
            if (arg->m_cb_download_flash_init)
                arg->m_cb_download_flash_init(arg->m_cb_download_flash_init_arg);
            last_percent = 0;
            DownloadFlashProgressContext backup_ctx = {
                arg, total, done, (U64)data.size(), (uint64_t)data.size(),
                &last_percent
            };
            rc = spft_brom_download_image(
                usb, backup_name.c_str(), data.data(), data.size(),
                download_flash_progress, &backup_ctx);
            if (rc != 0) {
                char msg[384];
                std::snprintf(msg, sizeof(msg),
                              "DA DOWNLOAD(0x010001) failed (rc=%d, status=0x%X, "
                              "part=%s, len=%llu)",
                              rc, (unsigned)spft::XFlashLastStatus(),
                              backup_name.c_str(),
                              (unsigned long long)data.size());
                return fail_operation(msg);
            }
            done += (U64)data.size();
        }
    }
    {
        int fin = spft_brom_xflash_finish_download(usb);
        if (fin != 0) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "DA END_DL/SHUTDOWN sequence failed "
                          "(rc=%d, status=0x%X, io=%s)",
                          fin, (unsigned)spft::XFlashLastStatus(),
                          spft::XFlashLastIoError());
            return fail_operation(msg);
        }
    }
    return S_DONE;
}

int FlashTool_Download(FLASHTOOL_API_HANDLE_T ft_handle,
                       const FlashTool_Download_Arg *arg,
                       FlashTool_Download_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
#if defined(__APPLE__)
    if (!ft_handle || !arg)
        return fail_operation("Invalid download arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("Download requires a connected DA");
    DL_HANDLE_T dl = arg->m_dl_handle;
    if (!dl)
        return fail_operation("No scatter/dl handle for download");
    const uint32_t storage = readback_storage_code(dl->platform_info.m_storage_type);
    if (storage == 0)
        return fail_operation("Unsupported download storage type");
    if (dl->platform_info.m_storage_type == HW_STORAGE_EMMC)
        return spft_ex_download_images(ft_handle, arg, dl);
    if (dl->checksum_level < 0 || dl->checksum_level > 3)
        return fail_operation("Invalid download checksum level");
    // Level 0 is the default ("DA DL All with Checksum" off) and needs no
    // DEVICE_CTRL.  Some DAs reject SET_CHECKSUM_LEVEL even for 0; mtkclient
    // ignores that notification, and calling it is only needed for levels 1-3.
    if (dl->checksum_level != 0 &&
        spft_brom_set_checksum_level((SpftUsbHandle *)ft_handle->usb_handle,
                                     (uint32_t)dl->checksum_level) != 0)
        return fail_operation("Failed to apply download checksum level");
    std::vector<DownloadImageSize> image_sizes(dl->roms.size());
    U64 total = 0;
    for (size_t i = 0; i < dl->roms.size(); ++i) {
        ROM_INFO &rom = dl->roms[i];
        if (rom.enable && rom.filesize) {
            if (!get_download_image_size(rom, image_sizes[i])) {
                if (g_last_error.empty())
                    return fail_operation("Cannot inspect a download image");
                return -1;
            }
            const U64 image_size = image_sizes[i].size;
            total += image_size;
            if (dl->platform_info.m_storage_type == HW_STORAGE_EMMC &&
                rom.part_id == EMMC_PART_BOOT1_BOOT2) {
                // The EMMC_BOOT1_BOOT2 scatter flag makes this image get
                // written twice (BOOT1 and BOOT2); count both in progress.
                total += image_size;
            }
        }
    }
    g_current_download_partition.clear();
    for (size_t i = 0; i < dl->roms.size(); ++i) {
        if (dl->roms[i].enable && dl->roms[i].filesize) {
            g_current_download_partition = dl->roms[i].name;
            break;
        }
    }
    if (arg->m_cb_download_flash_init)
        arg->m_cb_download_flash_init(arg->m_cb_download_flash_init_arg);
    size_t first_main_rom = (size_t)-1;
    size_t last_main_rom = (size_t)-1;
    for (size_t i = 0; i < dl->roms.size(); ++i) {
        const ROM_INFO &scan = dl->roms[i];
        if (scan.enable && scan.filesize &&
            scan.rom_type != SV5_BL_BIN && scan.rom_type != MBR_BIN) {
            if (first_main_rom == (size_t)-1)
                first_main_rom = i;
            last_main_rom = i;
        }
    }
    bool used_bootloader = false;
    U64 done = 0;
    const bool legacy_emmc_storage =
        dl->platform_info.m_storage_type == HW_STORAGE_EMMC ||
        dl->platform_info.m_storage_type == HW_STORAGE_SDMMC;
    if (legacy_emmc_storage && first_main_rom != (size_t)-1) {
        std::vector<std::vector<unsigned char>> bootloader_data;
        std::vector<spft::XFlashBootloaderImage> bootloader_images;
        for (size_t i = 0; i < dl->roms.size(); ++i) {
            const ROM_INFO &rom = dl->roms[i];
            if (!rom.enable || !rom.filesize || rom.rom_type != SV5_BL_BIN)
                continue;
            if (!rom.filepath[0])
                return fail_operation("Bootloader image has an empty path");
            std::ifstream in(rom.filepath, std::ios::binary);
            if (!in)
                return fail_operation("Cannot open the preloader image");
            std::vector<unsigned char> data((size_t)rom.filesize);
            if (!in.read((char *)data.data(), (std::streamsize)data.size()))
                return fail_operation("Cannot read the preloader image");
            bootloader_data.push_back(std::move(data));
            spft::XFlashBootloaderImage image{};
            image.enabled = true;
            image.address = rom.begin_addr;
            image.max_size = (uint32_t)rom.partition_size;
            image.boundary_addr = (uint32_t)(rom.begin_addr + rom.partition_size);
            image.attribute = 0;
            image.ac_enable = 0;
            image.ac_final_offset = 0;
            image.ac_length = 0;
            image.bl_size = (uint32_t)rom.filesize;
            image.data = nullptr;
            image.data_length = 0;
            bootloader_images.push_back(image);
        }
        for (size_t i = 0; i < bootloader_images.size(); ++i) {
            bootloader_images[i].data = bootloader_data[i].data();
            bootloader_images[i].data_length =
                (uint32_t)bootloader_data[i].size();
        }
        if (!bootloader_images.empty()) {
            uint8_t key_hash[32] = {};
            const int sec_rc =
                spft_brom_check_sec_info((SpftUsbHandle *)ft_handle->usb_handle);
            if (sec_rc != 0) {
                char msg[160];
                std::snprintf(msg, sizeof(msg),
                              "DA CHK_PC_SEC_INFO(0xE0) failed (rc=%d)", sec_rc);
                return fail_operation(msg);
            }
            const int rc = spft_brom_download_bootloader(
                (SpftUsbHandle *)ft_handle->usb_handle,
                (uint32_t)dl->platform_info.m_storage_type, key_hash,
                bootloader_images.data(), bootloader_images.size());
            if (rc != 0) {
                char msg[256];
                std::snprintf(msg, sizeof(msg),
                              "DA SDMMC_DOWNLOAD_BOOTLOADER(0x51) failed "
                              "(rc=%d, status=0x%X, images=%zu)",
                              rc, (unsigned)spft::XFlashLastStatus(),
                              bootloader_images.size());
                return fail_operation(msg);
            }
            used_bootloader = true;
            // Windows' main 0x61 stream skips SV5_BL_BIN entries; they were
            // already written by 0x51.  Keep the UI percentage denominator
            // consistent by accounting for the bootloader bytes now.
            for (size_t i = 0; i < dl->roms.size(); ++i) {
                const ROM_INFO &rom = dl->roms[i];
                if (!rom.enable || !rom.filesize ||
                    rom.rom_type != SV5_BL_BIN)
                    continue;
                const U64 image_size = image_sizes[i].size;
                done += image_size;
                if (dl->platform_info.m_storage_type == HW_STORAGE_EMMC &&
                    rom.part_id == EMMC_PART_BOOT1_BOOT2)
                    done += image_size;
            }
        }
    }
    unsigned int last_percent = 0;
    for (size_t i = 0; i < dl->roms.size(); ++i) {
        ROM_INFO &rom = dl->roms[i];
        if (!rom.enable || !rom.filesize)
            continue;
        if (used_bootloader && rom.rom_type == SV5_BL_BIN)
            continue;
        g_current_download_partition = rom.name;
        if (arg->m_cb_download_flash_init)
            arg->m_cb_download_flash_init(arg->m_cb_download_flash_init_arg);
        last_percent = 0;
        if (!rom.filepath[0])
            return fail_operation("Download ROM has an empty path");
        std::ifstream in(rom.filepath, std::ios::binary);
        if (!in)
            return fail_operation("Cannot open a download image");
        std::vector<unsigned char> data((size_t)rom.filesize);
        if (!in.read((char *)data.data(), (std::streamsize)data.size()))
            return fail_operation("Cannot read a download image");
        if (image_sizes[i].sparse) {
            U64 expanded_size = 0;
            if (!expand_android_sparse(data, expanded_size)) {
                if (g_last_error.empty())
                    return fail_operation("Cannot expand Android sparse image");
                return -1;
            }
        }
        const size_t padded = (data.size() + 511u) & ~size_t(511);
        data.resize(padded, 0);
        uint32_t part = rom.part_id;
        if (part == 0 && dl->platform_info.m_storage_type == HW_STORAGE_EMMC)
            part = 8; // EMMC_PART_USER
        if (part == 0 && dl->platform_info.m_storage_type == HW_STORAGE_UFS)
            part = 1; // UFS_PART_LU0
        // EMMC_PART_BOOT1_BOOT2 is a scatter flag, not a real eMMC section
        // (DA rejects it with STATUS_UNKNOWN_STORAGE_SECTION_TYPE).  Flash
        // the preloader into both hardware boot areas, as its comment says
        // it is the flag for a backup preloader.
        uint32_t parts[2] = { part, 0 };
        size_t part_count = 1;
        if (dl->platform_info.m_storage_type == HW_STORAGE_EMMC &&
            part == EMMC_PART_BOOT1_BOOT2) {
            parts[0] = EMMC_PART_BOOT1;
            parts[1] = EMMC_PART_BOOT2;
            part_count = 2;
        }
        for (size_t pi = 0; pi < part_count; ++pi) {
            DownloadFlashProgressContext progress_ctx = {
                arg, total, done, image_sizes[i].size, (uint64_t)data.size(),
                &last_percent
            };
            const bool use_legacy_emmc = (dl->platform_info.m_storage_type ==
                                              HW_STORAGE_EMMC ||
                                          dl->platform_info.m_storage_type ==
                                              HW_STORAGE_SDMMC) &&
                                         rom.rom_type != SV5_BL_BIN &&
                                         rom.rom_type != MBR_BIN &&
                                         first_main_rom != (size_t)-1;
            int rc;
            if (use_legacy_emmc) {
                const uint32_t flags =
                    (i == first_main_rom ? 1u : 0u) |
                    (i == last_main_rom ? 2u : 0u);
                rc = spft_brom_write_image61(
                    (SpftUsbHandle *)ft_handle->usb_handle, parts[pi],
                    rom.begin_addr, data.data(), data.size(),
                    (uint32_t)i, flags, download_flash_progress,
                    &progress_ctx);
            } else {
                rc = spft_brom_write_data_progress(
                    (SpftUsbHandle *)ft_handle->usb_handle,
                    storage, parts[pi], rom.begin_addr,
                    data.data(), data.size(),
                    download_flash_progress, &progress_ctx);
            }
            if (rc != 0) {
                char msg[384];
                if (use_legacy_emmc)
                    std::snprintf(msg, sizeof(msg),
                                  "DA SDMMC_WRITE_IMAGE(0x61) failed (rc=%d, "
                                  "status=0x%X, rom=%zu %s, part=%u, "
                                  "addr=0x%llX, len=%llu)",
                                  rc, (unsigned)spft::XFlashLastStatus(), i,
                                  rom.name, parts[pi],
                                  (unsigned long long)rom.begin_addr,
                                  (unsigned long long)data.size());
                else
                    std::snprintf(msg, sizeof(msg),
                                  "XFlash WRITE_DATA failed (rc=%d, status=0x%X, "
                                  "rom=%zu %s, part=%u, addr=0x%llX, len=%llu)",
                                  rc, (unsigned)spft::XFlashLastStatus(), i,
                                  rom.name, parts[pi],
                                  (unsigned long long)rom.begin_addr,
                                  (unsigned long long)data.size());
                return fail_operation(msg);
            }
            // Advance by the logical image size (not the padded transfer
            // size) so the percentage exactly reaches 100 at the last byte.
            done += image_sizes[i].size;
        }
    }
    return S_DONE;
#else
    (void)ft_handle;
    return fail_operation("not connected");
#endif
}
int FlashTool_EnableDRAM(FLASHTOOL_API_HANDLE_T ft_handle,
                         const DRAM_SETTING dram_setting,
                         FlashTool_EnableDRAM_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
#if defined(__APPLE__)
    if (!ft_handle || !r)
        return fail_operation("Invalid EnableDRAM arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("DA is not connected");

    // DA_cmd::CMD_EnableDRAM only sends a configuration block for the five
    // SV5 EMI_SETTINGS versions below.  For unknown versions v1 still sends
    // the command, version and apply word and lets the DA answer the status.
    uint32_t config_length = 0;
    switch (dram_setting.m_ver) {
        case 6: config_length = 0x3c; break;
        case 7: config_length = 0x40; break;
        case 8: config_length = 0x88; break;
        case 10: config_length = 0xb8; break;
        case 11: config_length = 0xa8; break;
        default: break;
    }
    const uint8_t *config = NULL;
    if (config_length != 0)
        config = reinterpret_cast<const uint8_t *>(&dram_setting.m_emi06);

    spft::XFlashDramInfo info{};
    const int rc = spft_brom_enable_dram(
        (SpftUsbHandle *)ft_handle->usb_handle, dram_setting.m_ver,
        config, config_length, 0x80000001u, &info);
    if (rc == 0) {
        r->m_ext_ram_ret = (STATUS_E)info.status;
        r->m_ext_ram_type = (HW_RAMType_E)info.type;
        r->m_ext_ram_chip_select = (HW_ChipSelect_E)info.chip_select;
        r->m_ext_ram_size = info.size;
        ft_handle->da_report.m_ext_ram_ret = (STATUS_E)info.status;
        ft_handle->da_report.m_ext_ram_type = (HW_RAMType_E)info.type;
        ft_handle->da_report.m_ext_ram_chip_select =
            (HW_ChipSelect_E)info.chip_select;
        ft_handle->da_report.m_ext_ram_size = info.size;
        return S_DONE;
    }
    // v1 maps low-numbered DA errors to MSP error 0xFC0.
    fail_operation((rc > 0 && rc < 1000)
                       ? "H/W detection failure! EXT_DRAM detection failure!"
                       : "EXT_DRAM detection failure!");
    return -1;
#else
    (void)ft_handle;
    (void)dram_setting;
    return fail_operation("not connected");
#endif
}
int FlashTool_EnableWatchDogTimeout(FLASHTOOL_API_HANDLE_T ft_handle,
                                    const FlashTool_EnableWDT_Arg *p_arg)
{
#if defined(__APPLE__)
    if (!ft_handle || !p_arg)
        return fail_operation("Invalid watchdog arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("WatchDog requires a connected DA");
    const uint32_t flags =
        (p_arg->m_reboot ? 1u : 0u) |
        (p_arg->m_async ? 2u : 0u) |
        (p_arg->m_dlbit ? 4u : 0u) |
        (p_arg->m_bNotResetRTCTime ? 8u : 0u);
    if (spft_brom_enable_watchdog((SpftUsbHandle *)ft_handle->usb_handle,
                                  p_arg->m_timeout_ms, flags) != 0)
        return fail_operation("DA watchdog command failed");
    return S_DONE;
#else
    (void)ft_handle;
    (void)p_arg;
    return fail_operation("not connected");
#endif
}
int FlashTool_Format(FLASHTOOL_API_HANDLE_T ft_handle,
                     const FlashTool_Format_Arg *arg,
                     FlashTool_Format_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
#if defined(__APPLE__)
    if (!ft_handle || !arg)
        return fail_operation("Invalid format arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("Format requires a connected DA");
    const uint32_t storage = readback_storage_code(arg->m_storage_type);
    if (storage == 0)
        return fail_operation("Unsupported format storage type");
    const FORMAT_CONFIG_T &cfg = arg->m_format_cfg;
    if (cfg.m_format_length == 0)
        return fail_operation("Invalid format length");
    uint32_t part = cfg.m_part_id;
    if (part == 0 && arg->m_storage_type == HW_STORAGE_EMMC)
        part = 8; // EMMC_PART_USER
    if (part == 0 && arg->m_storage_type == HW_STORAGE_UFS)
        part = 1; // UFS_PART_LU0
    if (arg->m_erase_flag >= NUTL_ERASE_FLAG_END)
        return fail_operation("Invalid NAND erase flag");
    if (arg->m_cb_format_report_init)
        arg->m_cb_format_report_init(arg->m_storage_type,
                                     cfg.m_format_begin_addr,
                                     cfg.m_format_length,
                                     arg->m_cb_format_report_init_arg);
    // Firmware Upgrade runs the legacy DoFormat before Ex's pre-download
    // sequence and its merged span starts at 0 (covers PGPT).  Snapshot the
    // current PGPT here so spft_ex_preformat can recover it like Ex does.
    LOGD("FlashTool_Format: storage_type=%d begin=0x%llx length=0x%llx",
         (int)arg->m_storage_type,
         (unsigned long long)cfg.m_format_begin_addr,
         (unsigned long long)cfg.m_format_length);
    if (arg->m_storage_type == HW_STORAGE_EMMC &&
        cfg.m_format_begin_addr < 0x8000u && cfg.m_format_length > 0)
        spft_ex_save_pgpt_before_format((SpftUsbHandle *)ft_handle->usb_handle);
    int rc = spft_brom_format((SpftUsbHandle *)ft_handle->usb_handle,
                              storage, part,
                              cfg.m_format_begin_addr,
                              cfg.m_format_length,
                              (uint32_t)arg->m_erase_flag);
    if (rc != 0)
        return fail_operation("XFlash FORMAT failed");
    if (arg->m_cb_format_report)
        arg->m_cb_format_report(100, arg->m_cb_format_report_arg);
    return S_DONE;
#else
    (void)ft_handle;
    return fail_operation("not connected");
#endif
}
const BOOT_RESULT *FlashTool_GetBootResult(FLASHTOOL_API_HANDLE_T h) { return h ? &h->boot_result : &g_boot_result; }
int FlashTool_GetDLHandle(FLASHTOOL_API_HANDLE_T h, DL_HANDLE_T *dl_handle)
{
    if (!h || !dl_handle) return S_INVALID_ARGUMENTS;
    *dl_handle = h->dl_handle;
    return S_DONE;
}
int FlashTool_GetProjectId(FLASHTOOL_API_HANDLE_T h, char *output_buf, unsigned int output_buf_len)
{
    if (!h || !output_buf || output_buf_len == 0) return S_INVALID_ARGUMENTS;
    output_buf[0] = '\0';
    if (!h->dl_handle) return S_DONE;
    SCATTER_Head_Info info{};
    DL_GetScatterInfo(h->dl_handle, &info);
    std::strncpy(output_buf, info.project, output_buf_len - 1);
    output_buf[output_buf_len - 1] = '\0';
    return S_DONE;
}
_BOOL FlashTool_IsToStop(FLASHTOOL_API_HANDLE_T h)
{
    // v1 FlashToolLib checks the same AP_STOP sentinel (0x2694) as the UI's
    // BackgroundWorker::is_stopping().  Treating any non-zero value as stop
    // would change the original contract.
    return (h && h->stop_flag_ptr && *h->stop_flag_ptr == 0x2694) ? _TRUE : _FALSE;
}
int FlashTool_IsConnectWithBootRom(const FLASHTOOL_API_HANDLE_T h, _BOOL *is_bootrom)
{
    if (!h || !is_bootrom) return S_INVALID_ARGUMENTS;
    *is_bootrom = h->bootrom_connected ? _TRUE : _FALSE;
    return S_DONE;
}
int FlashTool_GetSupportModem(FLASHTOOL_API_HANDLE_T h, ModemType_E *pModemType)
{
    if (!h || !pModemType) return S_INVALID_ARGUMENTS;
    *pModemType = (ModemType_E)h->modem_type;
    return S_DONE;
}
int FlashTool_EnableDAFinishCMD(const FLASHTOOL_API_HANDLE_T h,
                                const DAFinishCMD_E da_finish_cmd_status)
{
    if (!h) return fail_operation("invalid FlashTool handle");
    // v1 stores the enum when it is ENABLE_DA_FINISH_CMD (0) or
    // DISABLE_DA_FINISH_CMD (1) and ignores other values.
    if (da_finish_cmd_status == ENABLE_DA_FINISH_CMD ||
        da_finish_cmd_status == DISABLE_DA_FINISH_CMD)
        h->da_finish_cmd_status = (int)da_finish_cmd_status;
    return S_DONE;
}
int FlashTool_Rehabilitate(const FLASHTOOL_API_HANDLE_T h,
                           const DEVICE_STATUS device_status)
{
    if (!h) return fail_operation("invalid FlashTool handle");
    // v1 writes 1 to offset 0x3c0 before asking the DA to finish.
    h->da_finish_cmd_status = (int)DISABLE_DA_FINISH_CMD;
#if defined(__APPLE__)
    if (!h->connected || !h->usb_handle)
        return fail_operation("DA is not connected");
    if (spft_brom_rehabilitate((SpftUsbHandle *)h->usb_handle,
                               (uint32_t)device_status) != 0)
        return fail_operation("CMD_Finish() failed!");
    return S_DONE;
#else
    (void)device_status;
    return fail_operation("DA is not connected");
#endif
}
int FlashTool_GetDAReport(FLASHTOOL_API_HANDLE_T *p_ft_handle, DA_REPORT_T *p_da_report)
{
    if (!p_ft_handle || !*p_ft_handle || !p_da_report) return -1;
    std::memcpy(p_da_report, &(*p_ft_handle)->da_report, sizeof(*p_da_report));
    return S_DONE;
}
int FlashTool_SetDAReport(FLASHTOOL_API_HANDLE_T *p_ft_handle, DA_REPORT_T &da_report)
{
    if (!p_ft_handle || !*p_ft_handle) return -1;
    (*p_ft_handle)->da_report = da_report;
    return S_DONE;
}
void FlashTool_GetLastErrorMessage(FLASHTOOL_API_HANDLE_T h, char *err_msg)
{ if(err_msg){ const std::string &s = (h && !h->last_error.empty()) ? h->last_error : g_last_error; std::strcpy(err_msg, s.c_str()); } }
int FlashTool_GetReservedRomSize(FLASHTOOL_API_HANDLE_T, DL_HANDLE_T, U64 *p) { if(p) *p=0; return S_DONE; }
int FlashTool_MemoryTest(FLASHTOOL_API_HANDLE_T ft_handle,
                         const FlashTool_MemoryTest_Arg *p_mt_arg,
                         FlashTool_MemoryTest_Result *p_mt_result)
{
    if (p_mt_result)
        std::memset(p_mt_result, 0, sizeof(*p_mt_result));
    if (!p_mt_arg || !p_mt_result)
        return fail_operation("invalid memory test arguments");
#if defined(__APPLE__)
    if (!ft_handle || !ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("Memory test requires a connected DA");

    const uint32_t device = (uint32_t)p_mt_arg->m_memory_device;
    const uint32_t memory_io = (uint32_t)p_mt_arg->m_memory_io;
    const uint32_t method = (uint32_t)p_mt_arg->m_test_method;
    const uint32_t pattern = p_mt_arg->m_test_pattern;
    if (device >= HW_MEM_TYPE_END || method >= HW_MEM_TEST_TYPE_END)
        return fail_operation("invalid memory test arguments");
    if (method == HW_MEM_DUMP && p_mt_arg->m_size > 0 &&
        !p_mt_result->m_dump_buf)
        return fail_operation("invalid arguments! p_mt_result->m_dump_buf is NULL");
    if (memory_io >= HW_MEM_IO_TYPE_END)
        return fail_operation("invalid memory IO width");
    if (method == HW_MEM_PATTERN_TEST) {
        if ((memory_io == HW_MEM_IO_8BIT && pattern > 0xFFu) ||
            (memory_io == HW_MEM_IO_16BIT && pattern > 0xFFFFu))
            return fail_operation("memory test pattern does not fit the IO width");
    }
    if (device == HW_MEM_NAND && method == HW_MEM_IO_BUS_TEST)
        return fail_operation("HW_MEM_IO_BUS_TEST not supported on NAND Flash");
    if ((device == HW_MEM_EMMC || device == HW_MEM_UFS) &&
        method > HW_MEM_INC_DEC_TEST)
        return fail_operation("memory test method not supported on this storage");

    SpftMemoryTestCallbacks callbacks{};
    callbacks.init = p_mt_arg->m_cb_memorytest_progress_init;
    callbacks.init_context = p_mt_arg->m_cb_memorytest_progress_init_arg;
    callbacks.progress = p_mt_arg->m_cb_memorytest_progress;
    callbacks.progress_context = p_mt_arg->m_cb_memorytest_progress_arg;
    callbacks.bad_block = p_mt_arg->m_cb_memorytest_nand_bad_block_report;
    callbacks.bad_block_context =
        p_mt_arg->m_cb_memorytest_nand_bad_block_report_arg;

    SpftMemoryTestResult result{};
    const int rc = spft_brom_memory_test(
        (SpftUsbHandle *)ft_handle->usb_handle, device,
        p_mt_arg->m_start_addr, p_mt_arg->m_size, memory_io, method, pattern,
        p_mt_result->m_dump_buf, &callbacks, &result, p_mt_arg->m_p_stopflag);
    p_mt_result->m_ret = result.ret;
    p_mt_result->m_pass_pattern = result.pass_pattern;
    p_mt_result->m_fail_addr = result.fail_addr;
    p_mt_result->m_fail_pattern = result.fail_pattern;
    p_mt_result->m_fail_value = result.fail_value;
    p_mt_result->m_fail_pin = result.fail_pin;
    p_mt_result->m_fail_pin2 = result.fail_pin2;
    p_mt_result->m_num_bad_blocks = result.num_bad_blocks;
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "Memory test protocol failed (step %d)", rc);
        return fail_operation(message);
    }
    if (result.ret != S_DONE) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "Memory test failed (0x%08X)", result.ret);
        g_last_error = message;
        return (int)result.ret;
    }
    return S_DONE;
#else
    return fail_operation("Memory test is only implemented on macOS");
#endif
}

static uint8_t spft_flash_info_storage(FLASHTOOL_API_HANDLE_T h);

static bool spft_otp_handle_ready(FLASHTOOL_API_HANDLE_T h)
{
    return h && h->connected && h->usb_handle;
}

static bool spft_otp_range_valid(FLASHTOOL_API_HANDLE_T h, const OTP_T *otp)
{
    if (!otp) return false;
    if (!otp->m_data && otp->m_len != 0) return false;
    if (otp->m_len == 0) return true;
    if (otp->m_addr > 0xFFFFFFFFULL) return false;
    const uint64_t end = otp->m_addr + (uint64_t)otp->m_len;
    if (end < otp->m_addr) return false;
    uint32_t otp_size = 0;
    const int rc = spft_brom_otp_get_size((SpftUsbHandle *)h->usb_handle,
                                          spft_flash_info_storage(h),
                                          &otp_size);
    return rc == 0 && end <= (uint64_t)otp_size;
}

int FlashTool_OTP_Read(FLASHTOOL_API_HANDLE_T ft_handle, OTP_T *p_otp)
{
    if (!ft_handle || !p_otp)
        return fail_operation("invalid OTP arguments");
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    if (!spft_otp_range_valid(ft_handle, p_otp))
        return fail_operation("OTP range is outside the OTP area");
    if (p_otp->m_len == 0)
        return S_DONE;
    const int rc = spft_brom_otp_read(
        (SpftUsbHandle *)ft_handle->usb_handle,
        spft_flash_info_storage(ft_handle), (uint32_t)p_otp->m_addr,
        p_otp->m_len, p_otp->m_data, ft_handle->otp_block_num);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP read failed (step %d)", rc);
        return fail_operation(message);
    }
    return S_DONE;
}

int FlashTool_OTP_Write(FLASHTOOL_API_HANDLE_T ft_handle, const OTP_T *p_otp)
{
    if (!ft_handle || !p_otp)
        return fail_operation("invalid OTP arguments");
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    if (!spft_otp_range_valid(ft_handle, p_otp))
        return fail_operation("OTP range is outside the OTP area");
    const uint8_t storage = spft_flash_info_storage(ft_handle);
    if (storage == 1 && ((p_otp->m_addr & 1u) || (p_otp->m_len & 1u)))
        return fail_operation("NAND OTP offset and length must be even");
    uint32_t lock_status = 0;
    const int crc = spft_brom_otp_lock_check(
        (SpftUsbHandle *)ft_handle->usb_handle, storage,
        ft_handle->otp_block_num, &lock_status);
    if (crc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP lock status failed (step %d)", crc);
        return fail_operation(message);
    }
    if (lock_status != 0xC39)
        return fail_operation("OTP is locked");
    if (p_otp->m_len == 0)
        return S_DONE;
    const int rc = spft_brom_otp_write(
        (SpftUsbHandle *)ft_handle->usb_handle, storage,
        (uint32_t)p_otp->m_addr, p_otp->m_len, p_otp->m_data,
        ft_handle->otp_block_num);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP write failed (step %d)", rc);
        return fail_operation(message);
    }
    return S_DONE;
}

int FlashTool_OTP_Lock(FLASHTOOL_API_HANDLE_T ft_handle)
{
    if (!ft_handle)
        return fail_operation("invalid OTP arguments");
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    const int rc = spft_brom_otp_lock(
        (SpftUsbHandle *)ft_handle->usb_handle,
        spft_flash_info_storage(ft_handle), ft_handle->otp_block_num);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP lock failed (step %d)", rc);
        return fail_operation(message);
    }
    return S_DONE;
}

int FlashTool_OTP_LockCheckStatus(FLASHTOOL_API_HANDLE_T ft_handle)
{
    if (!ft_handle)
        return fail_operation("invalid OTP arguments");
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    uint32_t lock_status = 0;
    const int rc = spft_brom_otp_lock_check(
        (SpftUsbHandle *)ft_handle->usb_handle,
        spft_flash_info_storage(ft_handle), ft_handle->otp_block_num,
        &lock_status);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP lock status failed (step %d)", rc);
        return fail_operation(message);
    }
    /* v1 FlashTool_OTP_LockCheckStatus treats both legacy unlocked
       responses as success.  0xC39 is the usual eMMC/NAND response;
       0xC33 is accepted by the reference implementation as well. */
    if (lock_status == 0xC39 || lock_status == 0xC33)
        return S_DONE;
    return fail_operation("OTP is locked");
}

int FlashTool_OTP_CheckDevice(FLASHTOOL_API_HANDLE_T ft_handle)
{
    if (!ft_handle)
        return fail_operation("invalid OTP arguments");
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    const int rc = spft_brom_otp_check_device(
        (SpftUsbHandle *)ft_handle->usb_handle,
        spft_flash_info_storage(ft_handle));
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP device check failed (step %d)", rc);
        return fail_operation(message);
    }
    return S_DONE;
}

int FlashTool_OTP_GetSize(FLASHTOOL_API_HANDLE_T ft_handle,
                          unsigned int *otp_size)
{
    if (!ft_handle || !otp_size)
        return fail_operation("invalid OTP arguments");
    *otp_size = 0;
    if (!spft_otp_handle_ready(ft_handle))
        return fail_operation("not connected");
    uint32_t size = 0;
    const int rc = spft_brom_otp_get_size(
        (SpftUsbHandle *)ft_handle->usb_handle,
        spft_flash_info_storage(ft_handle), &size);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "OTP get size failed (step %d)", rc);
        return fail_operation(message);
    }
    *otp_size = size;
    return S_DONE;
}

int FlashTool_SetOTPAddress(FLASHTOOL_API_HANDLE_T ft_handle,
                            U64 uOTPBeginAddress)
{
    if (!ft_handle)
        return fail_operation("invalid OTP arguments");
    ft_handle->otp_block_num = uOTPBeginAddress;
    return S_DONE;
}

int FlashTool_GetIMEI_PID_SWV_Info(FLASHTOOL_API_HANDLE_T ft_handle,
                                   IMEI_PID_SWV_Info *pProductInfo)
{
    if (pProductInfo)
        std::memset(pProductInfo, 0, sizeof(*pProductInfo));
    if (!ft_handle || !pProductInfo)
        return S_INVALID_ARGUMENTS;
#if defined(__APPLE__)
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
    const int rc = spft_brom_read_imei_pid_swv(
        (SpftUsbHandle *)ft_handle->usb_handle, pProductInfo->m_uIMEI,
        pProductInfo->m_uPID, pProductInfo->m_uSWV);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "IMEI/PID/SWV command failed (%d)", rc);
        fail_operation(message);
        return rc;
    }
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}

int FlashTool_LoadConfigFile(ExternalMemoryConfig *external_memory_config,
                             const char *config_file)
{
    // The 5.2404 FlashToolLib.dll forwards this export to
    // FlashToolLib.v1.dll!FlashTool_LoadConfigFile (VA 0x100c3910).  That
    // implementation builds a YAML path string and loads the external-memory
    // document; it never touches its first argument.  The Qt frontend does not
    // call this API, but the exported contract is useful and needs to fail
    // predictably for missing/invalid input.  We validate the document root
    // and keep the first-argument behaviour identical (leave it untouched).
    (void)external_memory_config;
    if (!config_file || !*config_file)
        return S_INVALID_ARGUMENTS;

    std::ifstream in(config_file, std::ios::binary);
    if (!in) {
        fail_operation("cannot open external memory config file");
        return 0x3EA;
    }
    std::string text;
    char buffer[4096];
    while (in && text.size() <= (4u << 20)) {
        in.read(buffer, sizeof(buffer));
        text.append(buffer, (size_t)in.gcount());
    }
    if (text.find("external_memory") == std::string::npos) {
        fail_operation("invalid external memory config file");
        return 0x3EA;
    }
    return S_DONE;
}

int FlashTool_GetPLSecVersion(FLASHTOOL_API_HANDLE_T ft_handle,
                              unsigned int *bl_sec_version)
{
    if (!ft_handle || !bl_sec_version)
        return fail_operation("invalid BL security version arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
    uint32_t version = 0;
    const int rc = spft_brom_get_pl_sec_version(
        (SpftUsbHandle *)ft_handle->usb_handle, &version);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "BL security version command failed (%d)", rc);
        fail_operation(message);
        return rc;
    }
    *bl_sec_version = version;
    return S_DONE;
}

int FlashTool_PL_Chanllenge(FLASHTOOL_API_HANDLE_T ft_handle,
                            DATA_DIRECTION direct,
                            unsigned char *databuf,
                            unsigned int databuf_len)
{
    if (!ft_handle)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");

    // v1 0x100d0690: one-time enable of the preloader challenge.  The
    // original first asks a virtual method for the preloader version and
    // treats 0xFE as BROM mode; this port already tracks the same state.
    if (!ft_handle->pl_challenge_enabled) {
        if (ft_handle->bootrom_connected) {
            g_last_error = "device is in BROM mode, not preloader mode.";
            return 0x40060001;
        }
        const int rc = spft_brom_enable_pl_challenge(
            (SpftUsbHandle *)ft_handle->usb_handle);
        if (rc != 0) {
            char message[128];
            std::snprintf(message, sizeof(message),
                          "enable PL challenge failed (%d)", rc);
            fail_operation(message);
            return rc;
        }
        ft_handle->pl_challenge_enabled = true;
    }

    // v1 0x100d0880: DATA_DIRECT_INPUT writes to the device (slot +0x58),
    // DATA_DIRECT_OUTPUT reads exactly databuf_len bytes (slot +0x64), and an
    // invalid direction is reported as 0x7FC only after enabling.
    if (direct == DATA_DIRECT_INPUT) {
        if (databuf_len != 0 && !databuf)
            return S_INVALID_ARGUMENTS;
        const int rc = spft_brom_pl_challenge_write(
            (SpftUsbHandle *)ft_handle->usb_handle, databuf, databuf_len);
        if (rc != 0)
            return fail_operation("PL challenge write failed");
        return S_DONE;
    }
    if (direct == DATA_DIRECT_OUTPUT) {
        if (databuf_len != 0 && !databuf)
            return S_INVALID_ARGUMENTS;
        size_t actual = 0;
        const int rc = spft_brom_pl_challenge_read(
            (SpftUsbHandle *)ft_handle->usb_handle, databuf, databuf_len,
            &actual);
        if (rc != 0)
            return fail_operation("PL challenge read failed");
        if (actual != databuf_len) {
            char message[96];
            std::snprintf(message, sizeof(message),
                          "read data length not correct (%zu, expected %u)",
                          actual, databuf_len);
            fail_operation(message);
            return 0x7FC;
        }
        return S_DONE;
    }
    {
        char message[64];
        std::snprintf(message, sizeof(message),
                      "Invalid direct type: %d", (int)direct);
        fail_operation(message);
        return 0x7FC;
    }
}

int FlashTool_GetRPMBStatus(FLASHTOOL_API_HANDLE_T ft_handle,
                            flash_hw_status_e *rpmb_status)
{
    if (!ft_handle || !rpmb_status)
        return fail_operation("invalid RPMB status arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
    return flashtool_get_rpmb_status((HSESSION)ft_handle, rpmb_status);
}

int FlashTool_ChangeBaudrate(FLASHTOOL_API_HANDLE_T ft_handle,
                             const FlashTool_ChangeBaudrate_Arg *p_arg)
{
    if (!ft_handle || !p_arg)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    const int rc = spft_brom_change_uart_speed(
        (SpftUsbHandle *)ft_handle->usb_handle,
        (uint8_t)p_arg->m_baudrate,
        p_arg->m_baudrate_full_sync_count,
        reinterpret_cast<SpftHighSpeedBaudrateCallback>(
            p_arg->m_cb_set_high_speed_baudrate),
        p_arg->m_cb_set_high_speed_baudrate_arg);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "change baudrate command failed (%d)", rc);
        fail_operation(message);
        // The v1 export maps every internal DA command error (< 1000) to
        // S_FT_CHANGE_BAUDRATE_FAIL (0xFA6).
        return rc < 1000 ? (int)S_FT_CHANGE_BAUDRATE_FAIL : rc;
    }
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}

int FlashTool_RelayDA(FLASHTOOL_API_HANDLE_T ft_handle,
                      const GPIO_GPS_SETTING *p_gpio_gps)
{
    (void)p_gpio_gps;  // v1 ignores this argument; it calls ChangeUartSpeed(4,0,0x10).
    if (!ft_handle)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    const int rc = spft_brom_relay_da((SpftUsbHandle *)ft_handle->usb_handle);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "Relay DA command failed (%d)", rc);
        fail_operation(message);
    }
    return rc;
#else
    return fail_operation("not connected");
#endif
}

int FlashTool_UpdateConfig(FLASHTOOL_API_HANDLE_T ft_handle,
                           const FlashToolCfg_T *p_ft_cfg)
{
    if (!ft_handle || !p_ft_cfg)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    const int rc = spft_brom_update_flash_tool_cfg(
        (SpftUsbHandle *)ft_handle->usb_handle,
        p_ft_cfg->m_security_cfg.m_uint32);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "UpdateFlashToolCfg command failed (%d)", rc);
        fail_operation(message);
        // v1 maps every DA command error below 1000 to 0xFBC.
        return rc < 1000 ? 0xFBC : rc;
    }
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}

int FlashTool_PostProcess(FLASHTOOL_API_HANDLE_T ft_handle,
                          const FlashTool_PostProcess_Arg *p_arg)
{
    if (!ft_handle || !p_arg)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    const int rc = spft_brom_post_process(
        (SpftUsbHandle *)ft_handle->usb_handle,
        reinterpret_cast<SpftPostProcessInitCallback>(
            p_arg->m_cb_post_process_init),
        p_arg->m_cb_post_process_init_arg,
        reinterpret_cast<SpftPostProcessCallback>(p_arg->m_cb_post_process),
        p_arg->m_cb_post_process_arg);
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "PostProcess command failed (%d)", rc);
        fail_operation(message);
        // v1 maps every DA command communication error below 1000 to 0xFBB.
        return rc < 1000 ? 0xFBB : rc;
    }
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}

#if defined(__APPLE__)
// EFUSE raw register addresses resolved from v1's EfuseKeyToAddr
// (FUN_1012bd40) with the 32-bit Wine oracle.  The table ends at index
// 0x15 (CUSTK); those are the 22 settable EFUSE_KEY enum entries.
static const uint32_t kEfuseRegisterAddress[0x16] = {
    0x70014000u, 0x70014050u, 0x70014054u, 0x70014010u,
    0x70014008u, 0x7001400Cu, 0x70014068u, 0x70014074u,
    0x70024000u, 0x70024004u, 0x70024008u, 0x70024020u,
    0x70024028u, 0x70024030u, 0x70024038u, 0x70024040u,
    0x70024044u, 0x70024048u, 0x70024060u, 0x70024068u,
    0x70024070u, 0x70024090u,
};

static int spft_efuse_read_word(FLASHTOOL_API_HANDLE_T ft_handle,
                                uint32_t key, uint32_t *value)
{
    if (key >= sizeof(kEfuseRegisterAddress) / sizeof(kEfuseRegisterAddress[0]))
        return -1;
    return spft_brom_read32_words((SpftUsbHandle *)ft_handle->usb_handle,
                                  kEfuseRegisterAddress[key], value, 1);
}

static unsigned int spft_efuse_option(uint32_t value, uint32_t mask)
{
    return (value & mask) ? EFUSE_ENABLE : EFUSE_DISABLE;
}

static int spft_efuse_write_word(FLASHTOOL_API_HANDLE_T ft_handle,
                                 uint32_t key, uint32_t value)
{
    if (key >= sizeof(kEfuseRegisterAddress) / sizeof(kEfuseRegisterAddress[0]))
        return -1;
    uint32_t word = value;
    return spft_brom_write32_words((SpftUsbHandle *)ft_handle->usb_handle,
                                   kEfuseRegisterAddress[key], &word, 1);
}

static int spft_efuse_or_word(FLASHTOOL_API_HANDLE_T ft_handle,
                              uint32_t key, uint32_t bits)
{
    if (bits == 0)
        return 0;
    uint32_t value = 0;
    const int rc = spft_efuse_read_word(ft_handle, key, &value);
    if (rc != 0)
        return rc;
    if ((value & bits) == bits)
        return 0;
    return spft_efuse_write_word(ft_handle, key, value | bits);
}
#endif

int FlashTool_ReadEfuseAll_Ex(FLASHTOOL_API_HANDLE_T ft_handle,
                              Efuse_Common_Arg *common_arg,
                              Efuse_Secure_Arg *secure_arg,
                              Efuse_Lock_Arg *lock_arg,
                              Efuse_STB_Key_Arg *stb_arg,
                              Efuse_Extra_Arg *extra_arg)
{
    (void)stb_arg;
    (void)extra_arg;
    if (!ft_handle || !common_arg || !secure_arg || !lock_arg)
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    // v1 BRom_MT6276::Brom_ReadEfuseAll at 0x10021ab0 issues BRom_ReadCmd32
    // (0xD1) with a dword count for each EFUSE key, even when only the low
    // byte is used.  Map the values back to the public Efuse_* argument
    // structures using the field names of the compatibility headers.
    uint32_t value = 0;
    if (spft_efuse_read_word(ft_handle, 0x0B, &value) != 0)
        return fail_operation("Failed to read EFUSE_CTRL");
    common_arg->emmc_boot_dis = spft_efuse_option(value, 0x01);
    common_arg->nand_boot_dis = spft_efuse_option(value, 0x02);
    common_arg->usbdl_type = (value >> 2) & 0x03;
    common_arg->nand_boot_speedup_dis = spft_efuse_option(value, 0x10);

    if (spft_efuse_read_word(ft_handle, 0x0D, &value) != 0)
        return fail_operation("Failed to read USB PID EFUSE");
    common_arg->usb_pid = (unsigned short)(value & 0xFFFFu);
    if (spft_efuse_read_word(ft_handle, 0x0E, &value) != 0)
        return fail_operation("Failed to read USB VID EFUSE");
    common_arg->usb_vid = (unsigned short)(value & 0xFFFFu);

    // v1 optionally reads a six-byte custom PID/VID block when the legacy
    // pid_vid_custom_en field is greater than five.  That path uses a pointer
    // layout which differs from the v5.1720 headers we build against, and the
    // macOS UI never requests it (the default zero disables it).

    if (spft_efuse_read_word(ft_handle, 0x12, &value) != 0)
        return fail_operation("Failed to read EFUSE security control");
    secure_arg->jtag_dis = spft_efuse_option(value, 0x01);
    secure_arg->sbc_en = spft_efuse_option(value, 0x02);
    secure_arg->daa_en = spft_efuse_option(value, 0x04);
    secure_arg->sla_en = spft_efuse_option(value, 0x08);
    secure_arg->ack_en = spft_efuse_option(value, 0x10);
    secure_arg->acc_en = spft_efuse_option(value, 0x20);
    secure_arg->root_cert_en = spft_efuse_option(value, 0x80);
    // bit 0x40 lands in the sbc_pub_key union in the v5.1720 layout; it is
    // not one of the fields exposed for dump/restore by this front-end.

    if (secure_arg->ac_key.buf_len >= 16 && secure_arg->ac_key.buf) {
        uint32_t words[4];
        if (spft_brom_read32_words((SpftUsbHandle *)ft_handle->usb_handle,
                                   kEfuseRegisterAddress[0x14],
                                   words, 4) != 0)
            return fail_operation("Failed to read AC key EFUSE");
        std::memcpy(secure_arg->ac_key.buf, words, sizeof(words));
    }
    if (secure_arg->sbc_pub_key_u.r_sbc_pub_key_hash.buf_len >= 32 &&
        secure_arg->sbc_pub_key_u.r_sbc_pub_key_hash.buf) {
        uint32_t words[8];
        if (spft_brom_read32_words((SpftUsbHandle *)ft_handle->usb_handle,
                                   kEfuseRegisterAddress[0x15],
                                   words, 8) != 0)
            return fail_operation("Failed to read SBC public key hash EFUSE");
        std::memcpy(secure_arg->sbc_pub_key_u.r_sbc_pub_key_hash.buf,
                    words, sizeof(words));
    }

    if (spft_efuse_read_word(ft_handle, 0x0C, &value) != 0)
        return fail_operation("Failed to read EFUSE lock control");
    lock_arg->spare_lock = spft_efuse_option(value, 0x01);
    lock_arg->usb_id_lock = spft_efuse_option(value, 0x02);
    lock_arg->common_ctrl_lock = spft_efuse_option(value, 0x04);

    if (spft_efuse_read_word(ft_handle, 0x13, &value) != 0)
        return fail_operation("Failed to read EFUSE security lock");
    lock_arg->sbc_pubk_hash_lock = spft_efuse_option(value, 0x01);
    lock_arg->ackey_lock = spft_efuse_option(value, 0x02);
    lock_arg->sec_ctrl_lock = spft_efuse_option(value, 0x04);
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}

int FlashTool_ReadEfuseAll(FLASHTOOL_API_HANDLE_T h, Efuse_Common_Arg *common_arg,
                           Efuse_Secure_Arg *secure_arg,
                           Efuse_Lock_Arg *lock_arg)
{
    // v1 appends two NULL extension arguments for the non-Ex API.
    return FlashTool_ReadEfuseAll_Ex(h, common_arg, secure_arg, lock_arg, nullptr, nullptr);
}
static void spft_copy_flash_info_string(char *dst, size_t dst_size,
                                        const uint8_t *src, size_t src_size)
{
    if (!dst || dst_size == 0) return;
    size_t n = 0;
    while (n + 1 < dst_size && n < src_size && src[n] != '\0') {
        dst[n] = (char)src[n];
        ++n;
    }
    while (n < dst_size) dst[n++] = '\0';
}

static uint8_t spft_flash_info_storage(FLASHTOOL_API_HANDLE_T h)
{
    if (h && h->dl_handle) {
        const HW_StorageType_E t = h->dl_handle->platform_info.m_storage_type;
        if (t >= HW_STORAGE_NOR && t < HW_STORAGE_NONE)
            return (uint8_t)t;
    }
    if (h) {
        if (h->da_report.m_ufs_ret == S_DONE) return HW_STORAGE_UFS;
        if (h->da_report.m_emmc_ret == S_DONE) return HW_STORAGE_EMMC;
        if (h->da_report.m_nor_ret == S_DONE) return HW_STORAGE_NOR;
        if (h->da_report.m_nand_ret == S_DONE) return HW_STORAGE_NAND;
    }
    return HW_STORAGE_EMMC;
}

int FlashTool_ReadFlashInfo(FLASHTOOL_API_HANDLE_T ft_handle,
                            Flash_Status_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
    if (!ft_handle || !r)
        return fail_operation("invalid Flash info arguments");
#if defined(__APPLE__)
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
    uint8_t raw[0x1240] = {0};
    uint8_t version = 0;
    const int rc = spft_brom_read_flash_info(
        (SpftUsbHandle *)ft_handle->usb_handle, spft_flash_info_storage(ft_handle),
        &version, raw, sizeof(raw));
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "DA Flash info command failed (step %d)", rc);
        return fail_operation(message);
    }
    if (version != 1)
        return fail_operation("DA Flash info format version is not supported");
    // Response layout recovered from the 5.2404 v1 library (0x10069d30).
    spft_copy_flash_info_string(r->magic_num, sizeof(r->magic_num), raw, 24);
    spft_copy_flash_info_string(r->version, sizeof(r->version), raw + 0x18, 12);
    for (unsigned i = 0; i < MAX_LOAD_SECTIONS; ++i) {
        spft_copy_flash_info_string(r->part_info[i].image_name,
                                    sizeof(r->part_info[i].image_name),
                                    raw + 0xa3c + i * 16, 16);
        r->part_info[i].pc_checksum = read_le32(raw + 0x20 + i * 20);
        r->part_info[i].da_checksum = read_le32(raw + 0x24 + i * 20);
        spft_copy_flash_info_string(r->part_info[i].checksum_status,
                                    sizeof(r->part_info[i].checksum_status),
                                    raw + 0x28 + i * 20, 8);
        r->part_info[i].image_index = 0;
        r->part_info[i].pl_checksum = 0;
    }
    std::memcpy(r->ram_checksum, raw + 0xa1c, sizeof(r->ram_checksum));
    std::memcpy(r->download_status, raw + 0xa2c,
                sizeof(r->download_status));
    return S_DONE;
#else
    return fail_operation("Flash info is only implemented on macOS");
#endif
}
int FlashTool_ReadPartitionCount(FLASHTOOL_API_HANDLE_T ft_handle, unsigned int *p)
{
    if (p) *p = 0;
    if (!ft_handle || !ft_handle->dl_handle)
        return fail_operation("Partition information requires a loaded scatter file");
    if (!p)
        return -1;
    return spft_fill_partition_info(ft_handle->dl_handle, nullptr, 0, p);
}
int FlashTool_ReadPartitionInfo(FLASHTOOL_API_HANDLE_T ft_handle, PART_INFO *p, unsigned int max)
{
    if (!ft_handle || !ft_handle->dl_handle || !p)
        return fail_operation("Partition information requires a loaded scatter file");
    return spft_fill_partition_info(ft_handle->dl_handle, p, max, nullptr);
}
struct ReadbackSinkState {
    std::FILE *file;
    unsigned char *buffer;
    size_t capacity;
    size_t written;
};

static int readback_write_sink(void *context, const uint8_t *data, size_t length)
{
    ReadbackSinkState *s = (ReadbackSinkState *)context;
    if (!s) return -1;
    if (s->file) {
        if (length && std::fwrite(data, 1, length, s->file) != length)
            return -1;
    } else if (s->buffer) {
        if (length > s->capacity - s->written)
            return -1;
        std::memcpy(s->buffer + s->written, data, length);
    } else {
        return -1;
    }
    s->written += length;
    return 0;
}

static uint32_t readback_storage_code(HW_StorageType_E storage)
{
    switch (storage) {
    case HW_STORAGE_EMMC: return 0x1;  // MTK_DA_STORAGE_EMMC
    case HW_STORAGE_SDMMC: return 0x2; // MTK_DA_STORAGE_SDMMC
    case HW_STORAGE_NAND: return 0x10; // MTK_DA_STORAGE_NAND
    case HW_STORAGE_NOR: return 0x20;  // MTK_DA_STORAGE_NOR
    case HW_STORAGE_UFS: return 0x30;  // MTK_DA_STORAGE_UFS
    default: return 0;
    }
}

int FlashTool_Readback(FLASHTOOL_API_HANDLE_T ft_handle,
                       const FlashTool_Readback_Arg *arg,
                       FlashTool_Readback_Result *r)
{
    if (r) std::memset(r, 0, sizeof(*r));
#if defined(__APPLE__)
    if (!ft_handle || !arg || !arg->m_rb_handle)
        return fail_operation("Invalid readback arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("Readback requires a connected DA");
    const uint32_t storage = readback_storage_code(arg->m_storage_type);
    if (storage == 0)
        return fail_operation("Unsupported readback storage type");
    RB_HANDLE_T rb = arg->m_rb_handle;
    for (size_t i = 0; i < rb->entries.size(); ++i) {
        RB_INFO &e = rb->entries[i];
        if (!e.enable) continue;
        if (!e.readback_len)
            continue;
        uint32_t part = e.part_id;
        if (part == 0 && arg->m_storage_type == HW_STORAGE_EMMC)
            part = 8; // EMMC_PART_USER
        if (part == 0 && arg->m_storage_type == HW_STORAGE_UFS)
            part = 1; // UFS_PART_LU0
        if (arg->m_cb_readback_flash_init)
            arg->m_cb_readback_flash_init(arg->m_storage_type,
                                          e.readback_addr, e.readback_len,
                                          e.filepath,
                                          arg->m_cb_readback_flash_init_arg);
        ReadbackSinkState sink{};
        sink.capacity = (size_t)e.readback_len;
        if (e.output_type == RB_TO_FILE) {
            if (!e.filepath[0])
                return fail_operation("Readback output path is empty");
            sink.file = std::fopen(e.filepath, "wb");
            if (!sink.file)
                return fail_operation("Cannot open readback output file");
        } else {
            sink.buffer = (unsigned char *)e.read_to_buffer;
            if (!sink.buffer)
                return fail_operation("Readback buffer is null");
        }
        int rc = spft_brom_read_data((SpftUsbHandle *)ft_handle->usb_handle, storage, part,
                                     e.readback_addr, e.readback_len,
                                     readback_write_sink, &sink);
        if (sink.file) {
            std::fclose(sink.file);
            sink.file = nullptr;
        }
        if (rc != 0)
            return fail_operation("XFlash READ_DATA failed");
        if (sink.written != (size_t)e.readback_len)
            return fail_operation("Short readback payload");
        if (arg->m_cb_readback_flash)
            arg->m_cb_readback_flash(100, e.readback_len, e.readback_len,
                                     arg->m_cb_readback_flash_arg);
    }
    return S_DONE;
#else
    (void)ft_handle;
    return fail_operation("not connected");
#endif
}
int FlashTool_ReadFlashMemory(FLASHTOOL_API_HANDLE_T ft_handle,
                              const ReadFlashMemoryParameter *parameter,
                              ReadFlashMemoryResult *result)
{
    if (result) std::memset(result, 0, sizeof(*result));
#if defined(__APPLE__)
    if (!ft_handle || !parameter || !result)
        return fail_operation("Invalid read flash memory arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("ReadFlashMemory requires a connected DA");
    const uint32_t storage = readback_storage_code(parameter->m_flash_type);
    if (storage == 0)
        return fail_operation("Unsupported read flash memory storage type");
    if (parameter->m_addressing_mode != AddressingMode_PhysicalAddress &&
        parameter->m_addressing_mode != AddressingMode_LogicalAddress)
        return fail_operation("ReadFlashMemory block-index addressing is not supported");
    if (parameter->m_output_mode != OutputMode_ToBuffer &&
        parameter->m_output_mode != OutputMode_ToFile)
        return fail_operation("Invalid read flash memory output mode");
    if (parameter->m_length == 0)
        return S_DONE;

    ReadbackSinkState sink{};
    sink.capacity = (size_t)parameter->m_length;
    if (parameter->m_output_mode == OutputMode_ToFile) {
        if (!parameter->m_output || !parameter->m_output[0])
            return fail_operation("ReadFlashMemory output path is empty");
        sink.file = std::fopen((const char *)parameter->m_output, "wb");
        if (!sink.file)
            return fail_operation("Cannot open ReadFlashMemory output file");
    } else {
        sink.buffer = (unsigned char *)parameter->m_output;
        if (!sink.buffer)
            return fail_operation("ReadFlashMemory output buffer is null");
    }
    uint32_t part = 0;
    if (parameter->m_flash_type == HW_STORAGE_EMMC)
        part = 8;  // EMMC_PART_USER
    else if (parameter->m_flash_type == HW_STORAGE_UFS)
        part = 1;  // UFS_PART_LU0
    int rc = spft_brom_read_data((SpftUsbHandle *)ft_handle->usb_handle,
                                 storage, part, parameter->m_address,
                                 parameter->m_length, readback_write_sink, &sink);
    if (sink.file) {
        std::fclose(sink.file);
        sink.file = nullptr;
    }
    if (rc != 0)
        return fail_operation("XFlash READ_DATA failed");
    if (sink.written != (size_t)parameter->m_length)
        return fail_operation("Short read flash memory payload");
    result->m_num_bytes_read = (U64)sink.written;
    if (parameter->m_cb_progress)
        parameter->m_cb_progress(100, result->m_num_bytes_read,
                                 parameter->m_length,
                                 parameter->m_cb_progress_arg);
    return S_DONE;
#else
    (void)ft_handle;
    return fail_operation("not connected");
#endif
}
int FlashTool_RomGetCount(FLASHTOOL_API_HANDLE_T, DL_HANDLE_T d, unsigned int *p)
{ if(p) *p = d ? (unsigned int)d->roms.size() : 0; return S_DONE; }
int FlashTool_RomGetInfoAll(FLASHTOOL_API_HANDLE_T, DL_HANDLE_T d, ROM_INFO *p, unsigned int max)
{ if(!d||!p) return -1; unsigned n=(unsigned)std::min<size_t>(d->roms.size(),max); for(unsigned i=0;i<n;++i) p[i]=d->roms[i]; return S_DONE; }
int FlashTool_SetupUSBDL(FLASHTOOL_API_HANDLE_T *p_ft_handle, unsigned char enable_hs)
{
    if (!p_ft_handle || !*p_ft_handle)
        return fail_operation("Invalid USB handle");
    if (!enable_hs)
        return S_UNSUPPORTED_OPERATION;
    FLASHTOOL_API_HANDLE_T h = *p_ft_handle;
    if (!h->connected || !h->usb_handle)
        return fail_operation("DA is not connected");
    if (spft_brom_switch_usb_speed((SpftUsbHandle *)h->usb_handle) != 0)
        return fail_operation("XFlash SWITCH_USB_SPEED failed");
    return S_DONE;
}
int FlashTool_SetupUSBDL_EX(FLASHTOOL_API_HANDLE_T *p_ft_handle,
                            const USB_Setup_Info *p_usb_setup_info)
{
    if (!p_ft_handle || !*p_ft_handle)
        return fail_operation("Invalid USB handle");
    if (!p_usb_setup_info)
        return fail_operation("Invalid USB setup info");
    FLASHTOOL_API_HANDLE_T h = *p_ft_handle;
    if (!h->connected || !h->usb_handle)
        return fail_operation("DA is not connected");
#if defined(__APPLE__)
    if (spft_brom_setup_usb_dl_ex((SpftUsbHandle *)h->usb_handle,
                                  p_usb_setup_info->enable_hs,
                                  p_usb_setup_info->pid,
                                  p_usb_setup_info->vid) != 0)
        return fail_operation("Setup USB download failed");
    return S_DONE;
#else
    return S_UNSUPPORTED_OPERATION;
#endif
}
int FlashTool_DisableEMMCHWResetPin(FLASHTOOL_API_HANDLE_T ft_handle)
{
    if (!ft_handle || !ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("DA is not connected");
    const int rc = spft_brom_disable_emmc_hw_reset_pin(
        (SpftUsbHandle *)ft_handle->usb_handle);
    if (rc != 0)
        return fail_operation("DA_SDMMC_RESET_DIS_CMD failed");
    return S_DONE;
}
int FlashTool_SetEMMCHWResetPin(FLASHTOOL_API_HANDLE_T ft_handle,
                                emmc_hwreset_value value)
{
    if (!ft_handle || !ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("DA is not connected");
    const int rc = spft_brom_set_emmc_hw_reset_pin(
        (SpftUsbHandle *)ft_handle->usb_handle, (uint32_t)value);
    if (rc != 0)
        return fail_operation("XFlash SetEmmcHwresetPin failed");
    return S_DONE;
}

// The header declares this Windows-only callback registration block inside
// #ifdef _WIN32.  macOS uses IOKit and its own serial transport instead of
// these Win32 COM callbacks; retain the public symbols and registration
// storage so legacy callers can still link and unregister cleanly.
static void *g_legacy_com_callbacks[17];
void FlashTool_RegComFunctions(
    void *create_file, void *cancel_io, void *close_handle, void *write_file,
    void *read_file, void *get_last_error, void *flush_file_buffers,
    void *clear_comm_break, void *clear_comm_error, void *setup_comm,
    void *escape_comm_function, void *get_comm_properties,
    void *get_comm_state, void *get_comm_timeouts, void *purge_comm,
    void *set_comm_state, void *set_comm_timeouts)
{
    g_legacy_com_callbacks[0] = create_file;
    g_legacy_com_callbacks[1] = cancel_io;
    g_legacy_com_callbacks[2] = close_handle;
    g_legacy_com_callbacks[3] = write_file;
    g_legacy_com_callbacks[4] = read_file;
    g_legacy_com_callbacks[5] = get_last_error;
    g_legacy_com_callbacks[6] = flush_file_buffers;
    g_legacy_com_callbacks[7] = clear_comm_break;
    g_legacy_com_callbacks[8] = clear_comm_error;
    g_legacy_com_callbacks[9] = setup_comm;
    g_legacy_com_callbacks[10] = escape_comm_function;
    g_legacy_com_callbacks[11] = get_comm_properties;
    g_legacy_com_callbacks[12] = get_comm_state;
    g_legacy_com_callbacks[13] = get_comm_timeouts;
    g_legacy_com_callbacks[14] = purge_comm;
    g_legacy_com_callbacks[15] = set_comm_state;
    g_legacy_com_callbacks[16] = set_comm_timeouts;
}
void FlashTool_UnRegComFunctions()
{
    for (auto *&callback : g_legacy_com_callbacks)
        callback = nullptr;
}

int FlashTool_WriteCustFlashInfo(const FLASHTOOL_API_HANDLE_T ft_handle,
                                 const Flash_DL_Cust_Info *info)
{
    if (!ft_handle || !info)
        return fail_operation("invalid customer Flash info arguments");
#if defined(__APPLE__)
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
    const int rc = spft_brom_write_cust_flash_info(
        (SpftUsbHandle *)ft_handle->usb_handle, spft_flash_info_storage(ft_handle),
        (const uint8_t *)info->custom_dl_info, sizeof(info->custom_dl_info));
    if (rc != 0) {
        char message[96];
        std::snprintf(message, sizeof(message),
                      "DA customer Flash info command failed (step %d)", rc);
        return fail_operation(message);
    }
    return S_DONE;
#else
    return fail_operation("Customer Flash info is only implemented on macOS");
#endif
}
int FlashTool_WriteEfuseAll_Ex(FLASHTOOL_API_HANDLE_T ft_handle,
                               const Efuse_Common_Arg *common_arg,
                               const Efuse_Secure_Arg *secure_arg,
                               const Efuse_Lock_Arg *lock_arg,
                               const Efuse_STB_Key_Arg *stb_arg,
                               const Efuse_Extra_Arg *extra_arg)
{
    (void)stb_arg;
    (void)extra_arg;
    if (!ft_handle || (!common_arg && !secure_arg && !lock_arg))
        return S_INVALID_ARGUMENTS;
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("not connected");
#if defined(__APPLE__)
    int rc = 0;

    /*
     * BRom_MT6276::BRom_WriteEfuseCommon / WriteEfuseSecure / WriteEfuseLock
     * in FlashToolLib.v1.dll collect setting ids from EFUSE_ENABLE fields.
     * Each setting id maps to a register and a single-bit bitmask.  This
     * front-end applies those bits with BRom_WriteCmd32 (0xD4) directly.
     * BRom_ReadCmd32 (0xD1) obtains the non-blown bits so an update never
     * clears an EFUSE bit that was already programmed.
     */
    if (common_arg) {
        uint32_t bits = 0;
        if (common_arg->emmc_boot_dis == EFUSE_ENABLE)
            bits |= 0x01u;
        if (common_arg->nand_boot_dis == EFUSE_ENABLE)
            bits |= 0x02u;
        if (common_arg->usbdl_type_blow == EFUSE_ENABLE)
            bits |= 0x04u;
        if (common_arg->nand_boot_speedup_dis == EFUSE_ENABLE)
            bits |= 0x10u;
        rc = spft_efuse_or_word(ft_handle, 0x0B, bits);
        if (rc != 0)
            return fail_operation("Failed to write EFUSE_CTRL");

        if (common_arg->usb_id_blow == EFUSE_ENABLE) {
            uint32_t word = (uint32_t)common_arg->usb_pid;
            rc = spft_efuse_write_word(ft_handle, 0x0D, word);
            if (rc != 0)
                return fail_operation("Failed to write USB PID EFUSE");
            word = (uint32_t)common_arg->usb_vid;
            rc = spft_efuse_write_word(ft_handle, 0x0E, word);
            if (rc != 0)
                return fail_operation("Failed to write USB VID EFUSE");
        }

        if (common_arg->spare_blow == EFUSE_ENABLE) {
            if (common_arg->spare.buf_len < 6 || !common_arg->spare.buf)
                return fail_operation("EFUSE spare data is too short");
            uint32_t word = 0;
            std::memcpy(&word, common_arg->spare.buf, sizeof(word));
            rc = spft_efuse_write_word(ft_handle, 0x0F, word);
            if (rc != 0)
                return fail_operation("Failed to write EFUSE spare word 0");
            word = (uint8_t)common_arg->spare.buf[4];
            rc = spft_efuse_write_word(ft_handle, 0x10, word);
            if (rc != 0)
                return fail_operation("Failed to write EFUSE spare word 1");
            word = (uint8_t)common_arg->spare.buf[5];
            rc = spft_efuse_write_word(ft_handle, 0x11, word);
            if (rc != 0)
                return fail_operation("Failed to write EFUSE spare word 2");
        }
    }

    if (secure_arg) {
        uint32_t bits = 0;
        if (secure_arg->jtag_dis == EFUSE_ENABLE)
            bits |= 0x01u;
        if (secure_arg->sbc_en == EFUSE_ENABLE)
            bits |= 0x02u;
        if (secure_arg->daa_en == EFUSE_ENABLE)
            bits |= 0x04u;
        if (secure_arg->sla_en == EFUSE_ENABLE)
            bits |= 0x08u;
        if (secure_arg->ack_en == EFUSE_ENABLE)
            bits |= 0x10u;
        if (secure_arg->acc_en == EFUSE_ENABLE)
            bits |= 0x20u;
        if (secure_arg->root_cert_en == EFUSE_ENABLE)
            bits |= 0x80u;
        rc = spft_efuse_or_word(ft_handle, 0x12, bits);
        if (rc != 0)
            return fail_operation("Failed to write EFUSE security control");

        if (secure_arg->ac_key_blow == EFUSE_ENABLE) {
            if (secure_arg->ac_key.buf_len < 16 || !secure_arg->ac_key.buf)
                return fail_operation("EFUSE AC key is missing");
            uint32_t words[4];
            std::memcpy(words, secure_arg->ac_key.buf, sizeof(words));
            rc = spft_brom_write32_words(
                (SpftUsbHandle *)ft_handle->usb_handle,
                kEfuseRegisterAddress[0x14], words, 4);
            if (rc != 0)
                return fail_operation("Failed to write AC key EFUSE");
        }

        if (secure_arg->sbc_pubk_blow == EFUSE_ENABLE) {
            const _BUFFER *hash = &secure_arg->sbc_pub_key_u.r_sbc_pub_key_hash;
            if (hash->buf_len < 32 || !hash->buf)
                return fail_operation("EFUSE SBC public key hash is missing");
            uint32_t words[8];
            std::memcpy(words, hash->buf, sizeof(words));
            rc = spft_brom_write32_words(
                (SpftUsbHandle *)ft_handle->usb_handle,
                kEfuseRegisterAddress[0x15], words, 8);
            if (rc != 0)
                return fail_operation("Failed to write SBC public key hash EFUSE");
        }
    }

    if (lock_arg) {
        uint32_t bits = 0;
        if (lock_arg->spare_lock == EFUSE_ENABLE)
            bits |= 0x01u;
        if (lock_arg->usb_id_lock == EFUSE_ENABLE)
            bits |= 0x02u;
        if (lock_arg->common_ctrl_lock == EFUSE_ENABLE)
            bits |= 0x04u;
        rc = spft_efuse_or_word(ft_handle, 0x0C, bits);
        if (rc != 0)
            return fail_operation("Failed to write EFUSE lock control");

        bits = 0;
        if (lock_arg->sbc_pubk_hash_lock == EFUSE_ENABLE)
            bits |= 0x01u;
        if (lock_arg->ackey_lock == EFUSE_ENABLE)
            bits |= 0x02u;
        if (lock_arg->sec_ctrl_lock == EFUSE_ENABLE)
            bits |= 0x04u;
        rc = spft_efuse_or_word(ft_handle, 0x13, bits);
        if (rc != 0)
            return fail_operation("Failed to write EFUSE security lock");
    }
    return S_DONE;
#else
    return fail_operation("not connected");
#endif
}
int FlashTool_WriteEfuseAll(FLASHTOOL_API_HANDLE_T h, const Efuse_Common_Arg *common_arg,
                            const Efuse_Secure_Arg *secure_arg,
                            const Efuse_Lock_Arg *lock_arg)
{
    return FlashTool_WriteEfuseAll_Ex(h, common_arg, secure_arg, lock_arg, nullptr, nullptr);
}
int FlashTool_WriteFlashMemory(FLASHTOOL_API_HANDLE_T ft_handle,
                               const WriteFlashMemoryParameter *parameter)
{
#if defined(__APPLE__)
    if (!ft_handle || !parameter)
        return fail_operation("Invalid write flash memory arguments");
    if (!ft_handle->connected || !ft_handle->usb_handle)
        return fail_operation("WriteFlashMemory requires a connected DA");

    // v1 0x100cdae0 (argument check called from 0x100cd820): only NOR,
    // NAND, EMMC and SDMMC are accepted; UFS is not handled by this legacy
    // API.  The original also requires a non-null input pointer.
    switch (parameter->m_flash_type) {
    case HW_STORAGE_NOR:
    case HW_STORAGE_NAND:
    case HW_STORAGE_EMMC:
    case HW_STORAGE_SDMMC:
        break;
    default:
        return fail_operation("Unsupported write flash memory storage type");
    }
    if (parameter->m_addressing_mode != AddressingMode_BlockIndex &&
        parameter->m_addressing_mode != AddressingMode_PhysicalAddress &&
        parameter->m_addressing_mode != AddressingMode_LogicalAddress)
        return fail_operation("Invalid write flash memory addressing mode");
    if (parameter->m_input_mode != InputMode_FromBuffer &&
        parameter->m_input_mode != InputMode_FromFile)
        return fail_operation("Invalid write flash memory input mode");
    if (!parameter->m_input)
        return fail_operation("WriteFlashMemory input is null");

    const U64 input_length = parameter->m_input_length;
    if (input_length == 0)
        return S_DONE;
    if (input_length > (U64)((size_t)-1) - 511u)
        return fail_operation("WriteFlashMemory input is too large");
    const size_t length = (size_t)input_length;
    std::vector<unsigned char> data;
    if (parameter->m_input_mode == InputMode_FromBuffer) {
        data.assign((const unsigned char *)parameter->m_input,
                    (const unsigned char *)parameter->m_input + length);
    } else {
        std::ifstream in((const char *)parameter->m_input, std::ios::binary);
        if (!in)
            return fail_operation("Cannot open WriteFlashMemory input file");
        data.resize(length);
        if (!in.read((char *)data.data(), (std::streamsize)length))
            return fail_operation("Cannot read WriteFlashMemory input file");
    }

    U64 write_address = parameter->m_address;
    if (parameter->m_addressing_mode == AddressingMode_BlockIndex) {
        // SDMMCFlashWriter::WriteWithInputFromBuffer (0x100faa40) converts a
        // block index to a byte address with 0x200 (512 bytes) for the
        // EMMC/SDMMC backend.  Our NAND/NOR raw writer does not have the
        // same page/block translation tables, so fail explicitly instead of
        // writing at a wrong address.
        if (parameter->m_flash_type == HW_STORAGE_EMMC ||
            parameter->m_flash_type == HW_STORAGE_SDMMC) {
            if (write_address > (~(U64)0) / 512u)
                return fail_operation("WriteFlashMemory block index is too large");
            write_address *= 512u;
        } else {
            return fail_operation("WriteFlashMemory block-index addressing is not supported for this storage");
        }
    }
    if (parameter->m_container_length != 0 &&
        (parameter->m_flash_type == HW_STORAGE_NAND ||
         parameter->m_flash_type == HW_STORAGE_NOR))
        return fail_operation("WriteFlashMemory NAND/NOR container writes are not supported");

    // XFlashWriteData works on 512-byte aligned chunks (the download path
    // performs the same padding).  The caller's progress totals remain the
    // original requested byte count.
    const size_t padded = (length + 511u) & ~size_t(511u);
    data.resize(padded, 0);
    const uint32_t storage = readback_storage_code(parameter->m_flash_type);
    const int rc = spft_brom_write_data(
        (SpftUsbHandle *)ft_handle->usb_handle, storage, parameter->m_part_id,
        write_address, data.data(), (U64)padded);
    if (rc != 0)
        return fail_operation("XFlash WRITE_DATA failed in WriteFlashMemory");
    if (parameter->m_cb_progress)
        parameter->m_cb_progress(100, input_length, input_length,
                                 parameter->m_cb_progress_arg);
    return S_DONE;
#else
    (void)ft_handle;
    (void)parameter;
    return fail_operation("not connected");
#endif
}

// ---------------------------------------------------------------------------
// flashtoolEx (low-level session API used by newer code paths)
// ---------------------------------------------------------------------------
HSESSION flashtool_create_session() { return (HSESSION)(intptr_t)new FLASHTOOL_API_HANDLE(); }
status_t flashtool_destroy_session(HSESSION hs)
{ delete (FLASHTOOL_API_HANDLE *)(intptr_t)hs; return S_DONE; }
status_t flashtool_connect_brom(HSESSION, const char8 *, const file_info *, const file_info *, const callbacks_struct_t *) { return -1; }
status_t flashtool_connect_da(HSESSION, const file_info *, const file_info *, const file_info *, const connect_params_struct_t *, const callbacks_struct_t *) { return -1; }
status_t flashtool_download(HSESSION, const file_info *, const op_part_list_t *, uint32, const callbacks_struct_t *) { return -1; }
status_t flashtool_format_partition(HSESSION hs, const char8 *part_name,
                                     const callbacks_struct_t *callbacks)
{
#if defined(__APPLE__)
    FLASHTOOL_API_HANDLE *handle = (FLASHTOOL_API_HANDLE *)(intptr_t)hs;
    if (!handle || !handle->usb_handle || !part_name || !*part_name)
        return fail_operation("FORMAT_PARTITION requires an active XFlash connection");
    (void)callbacks;
    int rc = spft_brom_format_partition((SpftUsbHandle *)handle->usb_handle, part_name);
    if (rc != 0) {
        handle->last_error = "XFlash FORMAT_PARTITION (0x010006) failed";
        return rc;
    }
    return S_DONE;
#else
    (void)hs; (void)part_name; (void)callbacks;
    return -1;
#endif
}
status_t flashtool_get_rpmb_status(HSESSION hs, flash_hw_status_e *s)
{
#if defined(__APPLE__)
    FLASHTOOL_API_HANDLE *handle = (FLASHTOOL_API_HANDLE *)(intptr_t)hs;
    if (!handle || !handle->usb_handle || !s)
        return fail_operation("RPMB status requires an active XFlash connection");
    uint32_t value = 0;
    const int rc = spft_brom_get_rpmb_status(
        (SpftUsbHandle *)handle->usb_handle, &value);
    if (rc != 0) {
        handle->last_error = "XFlash GET_RPMB_STATUS (0x040010) failed";
        return rc;
    }
    *s = (flash_hw_status_e)value;
    return S_DONE;
#else
    (void)hs;
    (void)s;
    return -1;
#endif
}
status_t flashtool_read_partition_table(HSESSION, partition_info_list_t *l) { if(l) std::memset(l,0,sizeof(*l)); return -1; }
status_t flashtool_set_boot_flag(HSESSION, unsigned char, unsigned char, unsigned char) { return -1; }
status_t flashtool_switch_com(HSESSION, const char8 **, uint32) { return -1; }
status_t flashtool_upload(HSESSION, partition_info_list_t *, const callbacks_struct_t *) { return -1; }
status_t flashtool_waitfor_com(const char8 **, uint32, char8 *port_name) { if(port_name) port_name[0]=0; return -1; }

} // extern "C"
