#ifndef SPFT_BROM_PROTOCOL_H
#define SPFT_BROM_PROTOCOL_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace spft {

struct BromIo {
    void *context = nullptr;
    int (*write)(void *context, const uint8_t *data, size_t length,
                 size_t *transferred) = nullptr;
    int (*read)(void *context, uint8_t *data, size_t length,
                size_t *transferred) = nullptr;
};

// BROM GET_HW_CODE (0xFD): returns chip code and hardware version.
int BromGetHwCode(BromIo *io, uint16_t *hw_code, uint16_t *hw_version);

// BROM GET_HW_SW_VER (0xFC): returns sub code, hardware version and sw version.
int BromGetHwSwVer(BromIo *io, uint16_t *hw_sub_code,
                   uint16_t *hw_version, uint16_t *sw_version);

// BROM READ32 (0xD1): the command, base address and dword count are echoed
// back; a 16-bit status follows.  Each returned 32-bit word is transmitted
// in the same big-endian byte order as mtkclient's mtk_preloader.read32().
// Return 0 only when both the initial and final status are below 0x1000.
int BromRead32Words(BromIo *io, uint32_t address, uint32_t *words,
                    uint32_t dword_count);

// BROM WRITE32 (0xD4), recovered from BRom_MT6573::BRom_WriteCmd32
// (0x1001cba0, vtable slot +0x88).  Command, address and dword count are
// echoed; the response consists of an initial 16-bit status, the echoed
// data words, then two final 16-bit status values.
int BromWrite32Words(BromIo *io, uint32_t address, const uint32_t *words,
                     uint32_t dword_count);

// XOR checksum over little-endian 16-bit words (odd tail is zero-padded).
uint16_t DaChecksum(const uint8_t *data, size_t length);

// Optional callbacks used when the boot ROM answers 0x1D0D (SLA required).
typedef int (*BromSlaChallengeFn)(void *usr_arg, const unsigned char *challenge,
                                  unsigned int challenge_len,
                                  unsigned char **response,
                                  unsigned int *response_len);
typedef int (*BromSlaChallengeEndFn)(void *usr_arg, unsigned char *response);

// Send one DA image (0xD7) and upload its data.  data includes sig_len bytes
// of signature at the end, matching DA loader region[1].len / sig_len.
int BromSendDa(BromIo *io, uint32_t address, const uint8_t *data, size_t length,
               uint32_t sig_len, uint16_t hw_code,
               BromSlaChallengeFn sla_challenge = nullptr,
               void *sla_usr_arg = nullptr,
               BromSlaChallengeEndFn sla_end = nullptr);

// Jump to the DA entry point (0xD5).
int BromJumpDa(BromIo *io, uint32_t address);

// XFlash DA bring-up after JUMP_DA: wait for 0xC0, send SYNC_SIGNAL,
// SETUP_ENVIRONMENT, SETUP_HW_INIT_PARAMS and wait for the final SYNC reply.
// Returns 0 on success and a negative step code on failure.
int DaSyncAfterJump(BromIo *io, uint32_t log_level, uint32_t log_channel);

// XFlash GET_CHIP_ID (0x04000D) response: five little-endian 16-bit fields.
struct XFlashChipId {
    uint16_t hw_code;
    uint16_t hw_sub_code;
    uint16_t hw_version;
    uint16_t sw_version;
    uint16_t chip_evolution;
};

// XFlash GET_EMMC_INFO (0x040001) response.
struct XFlashEmmcInfo {
    uint32_t type;
    uint32_t block_size;
    uint64_t boot1_size;
    uint64_t boot2_size;
    uint64_t rpmb_size;
    uint64_t gp1_size;
    uint64_t gp2_size;
    uint64_t gp3_size;
    uint64_t gp4_size;
    uint64_t user_size;
    uint32_t cid[4];
    uint64_t fwver;
};

// XFlash GET_UFS_INFO (0x040004) response.
struct XFlashUfsInfo {
    uint32_t type;
    uint32_t block_size;
    uint64_t lu2_size;
    uint64_t lu1_size;
    uint64_t lu0_size;
    uint32_t cid[4];
};

// XFlash GET_NAND_INFO (0x040002) response tail fields (45 payload bytes).
struct XFlashNandInfo {
    uint32_t type;
    uint32_t page_size;
    uint32_t block_size;
    uint32_t spare_size;
    uint64_t total_size;
    uint64_t available_size;
    uint8_t bmt_exist;
    uint8_t nand_id[12];
};

// XFlash GET_NOR_INFO (0x040003) response (16 payload bytes).
struct XFlashNorInfo {
    uint32_t type;
    uint32_t page_size;
    uint64_t available_size;
};

// XFlash GET_RAM_INFO (0x04000C) response.  The DA answers with six 32-bit
// words (24 bytes) or six 64-bit words (48 bytes): SRAM type/base/size,
// then DRAM type/base/size.
struct XFlashRamInfo {
    uint32_t sram_type;
    uint64_t sram_base;
    uint64_t sram_size;
    uint32_t dram_type;
    uint64_t dram_base;
    uint64_t dram_size;
};

// Result of the legacy DA_ENABLE_DRAM (0xE8) configuration exchange.
struct XFlashDramInfo {
    uint32_t status;
    uint32_t type;
    uint32_t chip_select;
    uint64_t size;
};

// These issue an XFlash DEVICE_CTRL command and read its response packet.
// Return 0 on success.  Text responses are copied without a trailing NUL
// (out_len is optional); the caller supplies a NUL-terminated buffer.
int XFlashGetChipId(BromIo *io, XFlashChipId *out);
int XFlashGetDaVersion(BromIo *io, char *out, size_t capacity, size_t *out_len);
int XFlashGetConnectionAgent(BromIo *io, char *out, size_t capacity,
                             size_t *out_len);
int XFlashGetEmmcInfo(BromIo *io, XFlashEmmcInfo *out);
int XFlashGetUfsInfo(BromIo *io, XFlashUfsInfo *out);
int XFlashGetNandInfo(BromIo *io, XFlashNandInfo *out);
int XFlashGetNorInfo(BromIo *io, XFlashNorInfo *out);
int XFlashGetRamInfo(BromIo *io, XFlashRamInfo *out);
// DEVICE_CTRL 0x040007 (GET_PACKET_LENGTH): returns the DA's recommended
// write/read packet sizes.  mtkclient uses write_length as the per-write
// chunk size; 0x10000 was only a conservative fallback before this query.
int XFlashGetPacketLength(BromIo *io, uint32_t *write_length,
                          uint32_t *read_length);

// XFlash READ_DATA (0x010005).  Reads `length` bytes from the selected
// storage/partition and passes each data packet to sink (return non-zero to
// abort).  Return 0 only when the complete payload and final status arrived.
typedef int (*XFlashReadSink)(void *context, const uint8_t *data,
                              size_t length);
int XFlashReadData(BromIo *io, uint32_t storage, uint32_t partition,
                   uint64_t address, uint64_t length, XFlashReadSink sink,
                   void *context);

// XFlash WRITE_DATA (0x010004).  `length` must be a multiple of 512 and
// `data` contains the full padded payload.  The checksum is the low 16 bits
// of the byte sum, sent little-endian before each data packet.
// progress (optional) is called after every acknowledged 64K data packet;
// bytes_written is relative to the start of this write.
typedef void (*XFlashWriteProgress)(void *context, uint64_t bytes_written);
int XFlashWriteData(BromIo *io, uint32_t storage, uint32_t partition,
                    uint64_t address, const uint8_t *data, uint64_t length,
                    XFlashWriteProgress progress = nullptr,
                    void *progress_context = nullptr,
                    uint32_t max_chunk = 0);
// SP Flash Tool 5.2404's MT6765 FlashtoollibEx path uses Cmd.DOWNLOAD
// (0x010001) by partition name, not WRITE_DATA.  The Windows USB capture
// contains: DOWNLOAD+status, name+size+status, then per chunk
// [zero u32][sum-of-bytes u32][chunk data]+status.  `data` is sent exactly
// as supplied (including an Android sparse container when present).
int XFlashDownloadImage(BromIo *io, const char *partition_name,
                        const uint8_t *data, uint64_t length,
                        XFlashWriteProgress progress = nullptr,
                        void *progress_context = nullptr,
                        uint32_t max_chunk = 0);
// Legacy DA SDMMC_WRITE_IMAGE command (0x61).  SP Flash Tool 5.2404 uses
// this sequence for enabled non-BL/NON-MBR eMMC images after
// CMD_DownloadBootLoader.  `image_index` is the scatter index and
// `image_flags` is the 1/2/3 first/end flag computed by the caller.
int XFlashWriteImage61(BromIo *io, uint32_t partition, uint64_t address,
                       const uint8_t *data, uint64_t length,
                       uint32_t image_index, uint32_t image_flags,
                       XFlashWriteProgress progress = nullptr,
                       void *progress_context = nullptr,
                       bool send_phone_info = false);
// 5.2404 DA_cmd::CMD_DownloadBootLoader (0x51).  It uploads the enabled
// SV5_BL_BIN images (normally only the preloader) and must precede the
// 0x61 SDMMC_WRITE_IMAGE stream.  The fields mirror the values that
// 10061310 reads from its 5.2404 ROM_INFO; callers that only know the
// scatter core should pass the filesystem length in both bl_size/data_length
// and the partition length in max_size/boundary_addr.
struct XFlashBootloaderImage {
    bool enabled;
    uint64_t address;
    uint32_t boundary_addr;
    uint32_t attribute;
    uint32_t max_size;
    uint8_t ac_enable;
    uint32_t ac_final_offset;
    uint32_t ac_length;
    uint32_t bl_size;
    const uint8_t *data;
    uint32_t data_length;
};
int XFlashDownloadBootloader(BromIo *io, uint32_t storage_type,
                             const uint8_t key_hash[32],
                             const XFlashBootloaderImage *images,
                             size_t image_count,
                             XFlashWriteProgress progress = nullptr,
                             void *progress_context = nullptr,
                             bool send_phone_info = false);
int XFlashCheckSecInfo(BromIo *io);
// Last status word consumed from an XFlash status packet.  Callers use it
// only for diagnostics when a command fails.
uint32_t XFlashLastStatus();
const char *XFlashLastIoError();

// XFlash FORMAT (0x010003).  The DA may report STATUS_CONTINUE and a delay in
// milliseconds before the final STATUS_COMPLETE; this helper handles that
// handshake and returns 0 only after STATUS_COMPLETE.
int XFlashFormat(BromIo *io, uint32_t storage, uint32_t partition,
                 uint64_t address, uint64_t length, uint32_t erase_flag = 0);

// FlashtoollibEx's EMMC download path queries the device partition table and
// formats every non-protected span before sending the 0x010001 DOWNLOAD
// command.  These helpers mirror the exact 5.2404 USB capture:
//  - QueryNoParam: normal 0x010009 DEVICE_CTRL query (0x040009 on H506);
//  - FormatBegin: 0x020005 (whose 0xC0010004 reply is ignored) followed by
//    0x080001 with its two zero status packets;
//  - ReadPartitionTable: 0x010002 + ("PGPT"|"SGPT") read.
int XFlashDeviceCtrlQueryNoParam(BromIo *io, uint32_t control);
int XFlashPostBootCtrl(BromIo *io);
int XFlashDeviceCtrlNoPayload(BromIo *io, uint32_t control);
int XFlashFormatBegin(BromIo *io);
int XFlashReadPartitionTable(BromIo *io, const char *partition_name,
                             std::vector<uint8_t> *out_data);

// XFlash FORMAT_PARTITION (0x010006).  Unlike FORMAT it takes a partition
// name instead of an address/length: after DEVICE_CTRL/StartDlInfo and the
// FormatPartition command, the name is sent directly in a flow packet and
// the DA immediately starts the progress handshake.
int XFlashFormatPartition(BromIo *io, const char *partition_name);

// XFlash SET_RESET_KEY / SET_CHECKSUM_LEVEL DEVICE_CTRL parameter commands.
int XFlashSetResetKey(BromIo *io, uint32_t reset_key);
int XFlashSetChecksumLevel(BromIo *io, uint32_t level);

// XFlash SHUTDOWN (0x010007).  `mode` follows mtkclient's ShutDownModes:
// 0 = power off, 1 = home screen, 2 = fastboot.  The flag word is always
// sent as eight little-endian u32 values (hasflags + 7 zeroed fields).
int XFlashShutdown(BromIo *io, uint32_t mode);
int XFlashFinishDownload(BromIo *io);

// XFlash INIT_EXT_RAM (0x01000A): uploads EMI data extracted from a preloader
// when the XFlash DA reports that it was booted from BROM.
int XFlashInitExtRam(BromIo *io, const uint8_t *emi, size_t length);

// XFlash BOOT_TO (0x010008): upload and execute DA stage 2.  address/length
// are 64-bit little-endian; `data` contains the full region[2] payload.
int XFlashBootTo(BromIo *io, uint64_t address, const uint8_t *data,
                 uint64_t length);

// XFlash SLA_ENABLED_STATUS (0x040016).  Sets *enabled to the first
// little-endian u32 in the response.
int XFlashGetSlaEnabledStatus(BromIo *io, uint32_t *enabled);

// XFlash SWITCH_USB_SPEED (0x01000B).  The DA answers the command stream,
// then expects the 4-byte magic 0x0E8D2001 and re-enumerates its USB port at
// high speed.  The caller must rediscover/open the new port afterwards.
int XFlashSwitchUsbSpeed(BromIo *io);

// XFlash GET_DEV_FW_INFO (0x040013).  mtkclient takes the 16-byte DA SLA
// challenge from bytes [4..20) of the returned device info payload.
int XFlashGetDevFwInfo(BromIo *io, uint8_t challenge[16]);

// XFlash SET_REMOTE_SEC_POLICY (0x02000B) with a 256-byte DA SLA signature.
int XFlashSetRemoteSecPolicy(BromIo *io, const uint8_t *signature,
                             size_t length);

// Legacy memory-test command (0xFE) used by FlashTool_MemoryTest.  Unlike the
// XFlash commands above this is a raw byte stream (there is no 12-byte flow
// header), and every multi-byte field is big-endian.  The sequence is based
// on the shipped FlashToolLib v1 implementation; a 5.2404 device has not been
// available to confirm that the newer library uses the identical command.
struct XFlashMemoryTestCallbacks {
    int (*init)(void *context) = nullptr;
    void *init_context = nullptr;
    int (*progress)(unsigned int current_progress,
                    unsigned long long finished_bytes,
                    unsigned long long total_bytes, void *context) = nullptr;
    void *progress_context = nullptr;
    int (*bad_block)(unsigned long long bad_block_address,
                     void *context) = nullptr;
    void *bad_block_context = nullptr;
};

struct XFlashMemoryTestResult {
    uint32_t ret = 0;
    uint32_t pass_pattern = 0;
    uint64_t fail_addr = 0;
    uint32_t fail_pattern = 0;
    uint32_t fail_value = 0;
    uint32_t fail_pin = 0;
    uint32_t fail_pin2 = 0;
    uint32_t num_bad_blocks = 0;
};

// memory_device/test_method use HW_MemoryType_E / HW_MemoryTestMethod_E.
// For HW_MEM_DUMP (method 0), size bytes are read into dump_buf.  stop_flag
// is cleared on entry and may be set to MEMORYTEST_STOP (9876) by another
// thread to cancel the test.  Returns 0 when the wire exchange completed;
// inspect result->ret for the DA's non-zero error status.
int XFlashMemoryTest(BromIo *io, uint32_t memory_device, uint64_t start_addr,
                     uint64_t size, uint32_t memory_io, uint32_t test_method,
                     uint32_t test_pattern, uint8_t *dump_buf,
                     const XFlashMemoryTestCallbacks *callbacks,
                     XFlashMemoryTestResult *result, int *stop_flag);

/*
 * Legacy DA battery voltage command (0xD0) used by FlashTool_Check_Battery.
 * On success the DA answers 0x5A followed by a big-endian millivolt value.
 * Returns -5 when the DA does not answer 0x5A (unsupported / no battery),
 * and another negative value for an I/O or framing error.
 */
int XFlashCheckBattery(BromIo *io, uint32_t *voltage_mv);

// Legacy DA watchdog command (0xDB).  The timeout is expressed in 15.6 ms
// units, rounded, followed by a 4-byte big-endian flags word:
// bit0=m_reboot, bit1=m_async, bit2=m_dlbit, bit3=m_bNotResetRTCTime.
// The DA acknowledges with 0x5A.  Returns 0 when acknowledged.
int XFlashEnableWatchdog(BromIo *io, uint32_t timeout_ms, uint32_t flags);

// Legacy DA Flash Info commands used by the UFS memory-test path.
// 0xA7 [storage] -> 'Z' -> 1-byte format version -> raw response.  The 5.2404
// library reads 0x1240 bytes for version 1; version 0 uses a different layout
// and is not implemented yet.  On success `version` receives the format byte
// and `raw` receives exactly 0x1240 bytes.
int XFlashReadFlashInfo(BromIo *io, uint8_t storage, uint8_t *version,
                        uint8_t *raw, size_t raw_capacity);

// 0xA8 [storage] -> 'Z' -> 0x80 bytes.  The trailing data is a raw payload
// (Flash_DL_Cust_Info.custom_dl_info); no final acknowledgement was observed
// in the shipped v1 library.
int XFlashWriteCustFlashInfo(BromIo *io, uint8_t storage,
                            const uint8_t *data, size_t length);

// Legacy v1 DA OTP commands (recovered from FlashToolLib.v1.dll).  These are
// the old single-byte-command path; the newer 5.2404 XFlash OTP path uses
// commands 0x01000C / 0x01000D separately.  `storage` uses HW_StorageType_E
// values (smaller values use the legacy commands, EMMC/SDMMC use the 0x9x
// family).  Return 0 on success, negative transport/protocol errors.
int XFlashLegacyOtpGetSize(BromIo *io, uint8_t storage, uint32_t *size);
int XFlashLegacyOtpCheckDevice(BromIo *io, uint8_t storage);
int XFlashLegacyOtpRead(BromIo *io, uint8_t storage, uint32_t offset,
                        uint32_t length, uint8_t *data, uint64_t block_number);
int XFlashLegacyOtpWrite(BromIo *io, uint8_t storage, uint32_t offset,
                         uint32_t length, const uint8_t *data,
                         uint64_t block_number);
int XFlashLegacyOtpLockCheck(BromIo *io, uint8_t storage,
                             uint64_t block_number, uint32_t *status);
int XFlashLegacyOtpLock(BromIo *io, uint8_t storage,
                        uint64_t block_number);
// Legacy DA finish/rehabilitate command (0xD9): ACK 0x5A, BE32 device status,
// ACK 0x5A, then a 10 ms settle delay.  Recovered from the v1 implementation
// of FlashTool_Rehabilitate (FUN_1004e190).
int XFlashRehabilitate(BromIo *io, uint32_t device_status);
// Legacy USB descriptor change command (0x73): enable_hs, BE16 PID, BE16 VID,
// then a single 0x5A ACK.  Recovered from the v1 implementation of
// FlashTool_SetupUSBDL_EX (FUN_10064830) and its two-byte send helper.
int XFlashSetupUsbDlEx(BromIo *io, uint8_t enable_hs, uint16_t pid,
                       uint16_t vid);
// Legacy EMMC hardware-reset-pin disable command (0x64), followed by a
// single 0x5A ACK.  Recovered from v1 DA_cmd::CMD_SDMMC_Reset_Disable
// (FUN_10051380) and FlashTool_DisableEMMCHWResetPin (0x100d0590).
int XFlashDisableEmmcHwResetPin(BromIo *io);
// XFlash device-control 0x020007 (SetEmmcHwresetPin), reached by the 5.2404
// FlashTool_SetEMMCHWResetPin API through flashtool_device_control 0x103.
// The emmc_hwreset_value (0/1/2) is sent as a little-endian u32 after the
// command, with a status packet after both the command and the value.
int XFlashSetEmmcHwResetPin(BromIo *io, uint32_t value);
// Legacy DA read IMEI/PID/SWV command (0xA6).  A 'Z' acknowledgement is
// followed by a 16-byte IMEI, a 64-byte product ID and a 128-byte software
// version.  A different acknowledgement is followed by a BE32 status which is
// returned verbatim.  Recovered from v1 DA_cmd::CMD_Read_IMEI_PID_SWV_Info
// (FUN_10063ce0) and FlashTool_GetIMEI_PID_SWV_Info (0x100cf4b0).
int XFlashReadImeiPidSwv(BromIo *io, uint8_t *imei, uint8_t *pid,
                         uint8_t *swv);
// Legacy DA "get boot loader security version" command (0xBF): ACK 0x5A,
// followed by a BE32 security version.  Recovered from v1
// SECURE_DA_Cmd::CMD_Secure_USB_GetBLSecVersion (FUN_1013d660).
int XFlashGetPlSecVersion(BromIo *io, uint32_t *bl_sec_version);
// XFlash device-control 0x040010 (GetRpmbStatus).  DEVICE_CTRL performs the
// status handshake, then returns a data packet carrying the RPMB key state
// (flash_hw_status_e: 0x10 key exists, 0x11 key does not exist) followed by a
// final status packet.  Recovered from the 5.2404 device-control dispatcher
// (0x10B -> 0x040015 was neighbouring evidence) and the mtkclient XFlash
// implementation of GET_RPMB_STATUS; the payload is accepted as a 4-byte
// little-endian value (or a single byte, as used by some DA builds).
int XFlashGetRpmbStatus(BromIo *io, uint32_t *rpmb_status);
// Legacy DA DRAM configuration/enable command (0xE8).  The exchange matches
// v1 DA_cmd::CMD_EnableDRAM (FUN_1005e0d0): read the config-length/checksum
// handshake, send the selected EMI_SETTINGS block, then read type, chip-select
// and the 64-bit DRAM size.  Returns 0 on success, or the protocol error code
// used by the v1 implementation.  `apply_word` is the config word looked up
// from the "dram.cfg" INI key (default 0x80000001).
int XFlashEnableDram(BromIo *io, uint32_t dram_version,
                     const uint8_t *configuration, uint32_t configuration_length,
                     uint32_t apply_word, XFlashDramInfo *out);
// Legacy DA UpdateFlashToolCfg (0xE1), recovered from v1
// DA_cmd::CMD_UpdateFlashToolCfg (FUN_1005d9b0).  Sends the one-word
// FlashToolCfg_T, then follows the same series of ACK reads and status reads.
// Returns 0 on success (including the "status is no changed" case), a decoded
// DA status, or the v1 helper's small communication-error code.
int XFlashUpdateFlashToolConfig(BromIo *io, uint32_t config);

typedef int (*XFlashPostProcessInitCb)(void *context);
typedef int (*XFlashPostProcessCb)(unsigned char finished_percentage,
                                   void *context);

// Legacy DA POST_PROCESS command (0xD1), recovered from v1
// DA_cmd::CMD_PostProcess (FUN_1005cb90).  The DA may request up to `times`
// SEC_INFO/SEC_RO hashing rounds, optional callbacks, then reports progress
// through the erase/update steps and finally a BE32 download status.
// Returns 0 (including the "no MAC needed" bypass statuses 0xBFD/0xC02), a
// decoded DA status, or a small v1-style communication-error code.
int XFlashPostProcess(BromIo *io, XFlashPostProcessInitCb init_cb,
                      void *init_context, XFlashPostProcessCb progress_cb,
                      void *progress_context);

// XFlash READ_EFUSE (0x01000F).  Sends the 0xF8-byte zero yield argument,
// receives one raw efuse data packet, then sends a 4-byte zero acknowledgement.
// The returned length is the DA-reported payload size (0x42D4 on current DAs;
// callers must provide at least that much capacity to keep the raw image).
int XFlashReadEfuse(BromIo *io, uint8_t *out, size_t capacity, size_t *out_len);

// XFlash WRITE_EFUSE (0x01000E).  The DA takes a fixed 0x42D4-byte raw efuse
// image followed by a 0xF8-byte zero yield argument.  Two status packets are
// consumed: one after the data transfer and one after the slow efuse burn.
int XFlashWriteEfuse(BromIo *io, const uint8_t *data, size_t length);

} // namespace spft

#endif
