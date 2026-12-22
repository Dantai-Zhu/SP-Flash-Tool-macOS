// Scatter-file parser for the macOS compatibility core.
//
// MediaTek scatter files are a small YAML-like text format: a "general"
// header followed by one block per partition.  The front-end only consumes
// the resulting ROM_INFO list, so the parser keeps the original parsed
// representation out of the public ABI and fills that list directly.

#include "CoreCompatInternal.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string trim(const std::string &s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string upper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    return s;
}

std::string unquote(std::string s)
{
    s = trim(s);
    if (s.size() >= 2 &&
        ((s.front() == '"' && s.back() == '"') ||
         (s.front() == '\'' && s.back() == '\'')))
        s = s.substr(1, s.size() - 2);
    return trim(s);
}

void strip_inline_comment(std::string &s)
{
    const size_t p = s.find(" #");
    if (p != std::string::npos)
        s.resize(p);
}

// Split "key: value" or "- key: value" into a canonical lower-case key and
// the trimmed value.  Returns false for blank/comment lines.
bool split_kv(const std::string &line, std::string &key, std::string &value)
{
    std::string s = trim(line);
    if (s.empty() || s[0] == '#') return false;
    if (s[0] == '-') s = trim(s.substr(1));
    const size_t colon = s.find(':');
    if (colon == std::string::npos) return false;
    key = trim(s.substr(0, colon));
    value = trim(s.substr(colon + 1));
    strip_inline_comment(value);
    value = unquote(value);
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return !key.empty();
}

U64 parse_num(const std::string &value, bool *ok = nullptr)
{
    std::string s = trim(value);
    if (s.empty()) {
        if (ok) *ok = false;
        return 0;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    const bool good = (end && end != s.c_str() && *end == '\0' && errno == 0);
    if (ok) *ok = good;
    return static_cast<U64>(good ? v : 0);
}

bool parse_bool(const std::string &value, bool def = false)
{
    const std::string s = upper(trim(value));
    if (s == "TRUE" || s == "1" || s == "YES" || s == "Y") return true;
    if (s == "FALSE" || s == "0" || s == "NO" || s == "N") return false;
    return def;
}

std::string normalized_storage(std::string s)
{
    s = upper(trim(s));
    if (s.rfind("HW_STORAGE_", 0) == 0) s = s.substr(11);
    return s;
}

int storage_enum(const std::string &value)
{
    const std::string s = normalized_storage(value);
    if (s == "EMMC") return HW_STORAGE_EMMC;
    if (s == "UFS") return HW_STORAGE_UFS;
    if (s == "NAND") return HW_STORAGE_NAND;
    if (s == "NOR") return HW_STORAGE_NOR;
    if (s == "SDMMC") return HW_STORAGE_SDMMC;
    return HW_STORAGE_NONE;
}

U32 region_id(const std::string &value)
{
    const std::string s = upper(trim(value));
    if (s == "EMMC_BOOT_1") return EMMC_PART_BOOT1;
    if (s == "EMMC_BOOT_2") return EMMC_PART_BOOT2;
    if (s == "EMMC_RPMB") return EMMC_PART_RPMB;
    if (s == "EMMC_GP1") return EMMC_PART_GP1;
    if (s == "EMMC_GP2") return EMMC_PART_GP2;
    if (s == "EMMC_GP3") return EMMC_PART_GP3;
    if (s == "EMMC_GP4") return EMMC_PART_GP4;
    if (s == "EMMC_USER" || s == "EMMC_PART_USER") return EMMC_PART_USER;
    if (s == "EMMC_BOOT1_BOOT2") return EMMC_PART_BOOT1_BOOT2;
    if (s == "UFS_LU0") return UFS_PART_LU0;
    if (s == "UFS_LU1") return UFS_PART_LU1;
    if (s == "UFS_LU2") return UFS_PART_LU2;
    if (s == "UFS_LU0_LU1") return UFS_PART_LU0_LU1;
    return 0;
}

ROM_TYPE rom_type(const std::string &value)
{
    const std::string s = upper(trim(value));
    if (s == "NORMAL_ROM") return NORMAL_ROM;
    if (s == "SV5_BL_BIN") return SV5_BL_BIN;
    if (s == "YAFFS_IMG") return YAFFS_IMG;
    if (s == "MBR_BIN") return MBR_BIN;
    if (s == "UBI_IMG") return UBI_IMG;
    if (s == "EXT4_IMG") return EXT4_IMG;
    if (s == "FAT_IMG") return FAT_IMG;
    if (s == "F2FS_IMG") return F2FS_IMG;
    if (s == "FTL20_IMG") return FTL20_IMG;
    bool ok = false;
    const U64 n = parse_num(s, &ok);
    if (ok) return static_cast<ROM_TYPE>(n);
    return UNKNOWN_BIN;
}

Partition_Operation_E operation_type(const std::string &value)
{
    std::string s = upper(trim(value));
    if (s.rfind("OPER_", 0) == 0) s = s.substr(5);
    if (s == "BOOTLOADERS") return OPER_BOOTLOADERS;
    if (s == "UPDATE") return OPER_UPDATE;
    if (s == "INVISIBLE") return OPER_INVISIBLE;
    if (s == "PROTECTED") return OPER_PROTECTED;
    if (s == "RESERVED") return OPER_RESERVED;
    if (s == "BINREGION") return OPER_BINREGION;
    if (s == "UNKNOWN") return OPER_UNKNOWN;
    return OPER_UPDATE;
}

void copy_field(char *dst, size_t cap, const std::string &src)
{
    if (!dst || cap == 0) return;
    const size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

std::string dirname_of(const std::string &path)
{
    const size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? std::string(".") : path.substr(0, p);
}

std::string resolve_path(const std::string &scatter_path, std::string file)
{
    if (file.empty()) return file;
    const std::string u = upper(file);
    if (u == "NONE" || u == "NULL") return std::string();
    std::replace(file.begin(), file.end(), '\\', '/');
    if (file[0] == '/')
        return file;
    if (file.size() > 1 && file[1] == ':')
        return file;  // Do not pretend a Windows drive path exists on macOS.
    const std::string direct = dirname_of(scatter_path) + "/" + file;
    {
        std::ifstream probe(direct.c_str(), std::ios::binary);
        if (probe.good()) return direct;
    }
    // Some vendor H506 packages ship the downloadable images under the
    // "-verified" name while the scatter still refers to the plain name
    // (md1img.img -> md1img-verified.img, logo.bin -> logo-verified.bin).
    // The Windows 5.2404 tool finds these files; do the same without
    // requiring the user to edit the scatter file.
    const size_t slash = file.find_last_of('/');
    const size_t dot = file.find_last_of('.');
    if (dot != std::string::npos &&
        (slash == std::string::npos || dot > slash)) {
        std::string verified = file;
        verified.insert(dot, "-verified");
        const std::string candidate = dirname_of(scatter_path) + "/" + verified;
        std::ifstream probe(candidate.c_str(), std::ios::binary);
        if (probe.good()) return candidate;
    }
    return direct;
}

struct PartitionBlock {
    ROM_INFO rom{};
    bool has_begin = false;
    bool is_download = true;
    bool is_reserved = false;
    U64 linear_addr = 0;
    U64 physical_addr = 0;
    std::string file_name;
    std::string region;
    std::string storage;
    std::string name;
};

void finish_partition(PartitionBlock &b, U64 index,
                      const std::string &scatter_filepath)
{
    if (b.name.empty()) return;
    if (b.rom.rom_type == 0)
        b.rom.rom_type = NORMAL_ROM;
    b.rom.index = static_cast<unsigned short>(index);
    b.rom.addr_type = ABSOLUTE_ADDR;
    b.rom.region_addr = b.has_begin ? b.physical_addr : b.linear_addr;
    b.rom.begin_addr = b.has_begin ? b.linear_addr : b.physical_addr;
    b.rom.end_addr = b.rom.begin_addr + b.rom.partition_size;
    b.rom.enable = b.is_download ? _TRUE : _FALSE;
    // "is_download" is what controls whether an item is presented in the
    // download table.  Items not meant for download are hidden.
    b.rom.item_is_visable = b.is_download ? _TRUE : _FALSE;
    b.rom.is_reserved = b.is_reserved ? _TRUE : _FALSE;
    b.rom.part_id = region_id(b.region);
    const std::string path = resolve_path(scatter_filepath, b.file_name);
    copy_field(b.rom.filepath, sizeof(b.rom.filepath), path);
    b.rom.filesize = 0;
    std::ifstream image(path.c_str(), std::ios::binary | std::ios::ate);
    if (image.good()) {
        const std::streamoff size = image.tellg();
        if (size > 0) {
            b.rom.filesize = static_cast<U64>(size);
            // The 5.2404 core displays the inclusive end address of the image.
            b.rom.end_addr = b.rom.begin_addr + b.rom.filesize - 1;
        }
    }
}

} // namespace

extern "C" int spft_scatter_load(DL_HANDLE *dl, const char *scatter_filepath)
{
    if (!dl || !scatter_filepath)
        return -1;

    std::ifstream in(scatter_filepath, std::ios::binary);
    if (!in)
        return -1;
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);

    std::vector<ROM_INFO> roms;
    SCATTER_Head_Info head{};
    std::string storage_name;
    std::string platform_name;

    enum Section { NONE, GENERAL, PARTITION };
    Section section = NONE;
    PartitionBlock current;
    bool have_current = false;
    U64 next_index = 0;

    auto flush_current = [&]() {
        if (have_current) {
            finish_partition(current, next_index, scatter_filepath);
            if (!current.name.empty()) {
                roms.push_back(current.rom);
                ++next_index;
            }
        }
        current = PartitionBlock();
        have_current = false;
    };

    std::istringstream lines(text);
    std::string raw;
    while (std::getline(lines, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        const std::string t = trim(raw);
        if (t.empty() || t[0] == '#') continue;

        // Section markers look like "- general: MTK_PLATFORM_CFG" and
        // "- partition_index: SYS0".
        if (t[0] == '-') {
            std::string k, v;
            if (split_kv(t, k, v)) {
                if (k == "general") {
                    flush_current();
                    section = GENERAL;
                    copy_field(head.name, sizeof(head.name), v);
                    continue;
                }
                if (k == "partition_index" || k == "partition_name") {
                    flush_current();
                    section = PARTITION;
                    have_current = true;
                    if (k == "partition_name") {
                        current.name = v;
                        copy_field(current.rom.name, sizeof(current.rom.name), v);
                    }
                    continue;
                }
                // A key line in the general block may itself start with '-'.
                if (section == GENERAL) {
                    // handled below
                } else if (section == PARTITION) {
                    // handled below
                } else {
                    continue;
                }
            } else {
                continue;
            }
        }

        std::string key, value;
        if (!split_kv(t, key, value)) continue;

        if (section == GENERAL) {
            if (key == "config_version") {
                copy_field(head.version, sizeof(head.version), value);
                dl->scatter_version = value;
            } else if (key == "platform") {
                copy_field(head.platform, sizeof(head.platform), value);
                platform_name = value;
            } else if (key == "project") {
                copy_field(head.project, sizeof(head.project), value);
            } else if (key == "storage") {
                copy_field(head.storage, sizeof(head.storage), value);
                storage_name = value;
            } else if (key == "boot_channel") {
                copy_field(head.bootChannel, sizeof(head.bootChannel), value);
            } else if (key == "block_size") {
                const U64 n = parse_num(value);
                head.blockSize = static_cast<U32>(n);
            } else if (key == "name" && head.name[0] == '\0') {
                copy_field(head.name, sizeof(head.name), value);
            }
        } else if (section == PARTITION) {
            if (!have_current) {
                have_current = true;
            }
            if (key == "partition_name") {
                current.name = value;
                copy_field(current.rom.name, sizeof(current.rom.name), value);
            } else if (key == "file_name") {
                current.file_name = value;
            } else if (key == "is_download") {
                current.is_download = parse_bool(value, true);
            } else if (key == "type") {
                current.rom.rom_type = rom_type(value);
            } else if (key == "linear_start_addr") {
                bool ok = false;
                const U64 n = parse_num(value, &ok);
                if (ok) { current.linear_addr = n; current.has_begin = true; }
            } else if (key == "physical_start_addr") {
                current.physical_addr = parse_num(value);
            } else if (key == "partition_size") {
                current.rom.partition_size = parse_num(value);
            } else if (key == "region") {
                current.region = value;
            } else if (key == "storage") {
                current.storage = value;
            } else if (key == "is_reserved") {
                current.is_reserved = parse_bool(value, false);
            } else if (key == "operation_type") {
                current.rom.operation_type = operation_type(value);
            }
        }
    }
    flush_current();

    if (roms.empty())
        return -1;

    copy_field(head.storage, sizeof(head.storage), normalized_storage(storage_name));
    copy_field(head.platform, sizeof(head.platform), upper(platform_name));
    dl->scatter_info = head;
    dl->scatter_version = head.version;
    std::memset(&dl->platform_info, 0, sizeof(dl->platform_info));
    copy_field(dl->platform_info.m_szBBChipType,
               sizeof(dl->platform_info.m_szBBChipType), platform_name);
    copy_field(dl->platform_info.m_szStorageType,
               sizeof(dl->platform_info.m_szStorageType),
               normalized_storage(storage_name));
    dl->platform_info.m_bbchip_type = UNKNOWN_BBCHIP_TYPE;
    dl->platform_info.m_storage_type =
        static_cast<HW_StorageType_E>(storage_enum(storage_name));
    dl->roms = std::move(roms);
    dl->combo_sci = false;
    return S_DONE;
}
