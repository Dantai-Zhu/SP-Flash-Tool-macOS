#ifndef SPFT_USB_TRANSPORT_H
#define SPFT_USB_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SpftUsbHandle SpftUsbHandle;

typedef struct {
    int (*init)(void *context);
    void *init_context;
    int (*progress)(unsigned int current_progress,
                    unsigned long long finished_bytes,
                    unsigned long long total_bytes, void *context);
    void *progress_context;
    int (*bad_block)(unsigned long long bad_block_address, void *context);
    void *bad_block_context;
} SpftMemoryTestCallbacks;

typedef struct {
    uint32_t ret;
    uint32_t pass_pattern;
    uint64_t fail_addr;
    uint32_t fail_pattern;
    uint32_t fail_value;
    uint32_t fail_pin;
    uint32_t fail_pin2;
    uint32_t num_bad_blocks;
} SpftMemoryTestResult;

typedef int (*SpftHighSpeedBaudrateCallback)(void *com_handle,
                                             unsigned char baudrate_id,
                                             void *usr_arg);
typedef int (*SpftPostProcessInitCallback)(void *usr_arg);
typedef int (*SpftPostProcessCallback)(unsigned char finished_percentage,
                                       void *usr_arg);

/*
 * Open the IOUSBHostDevice at an IOService registry path (as returned by
 * FindUSBDevice in DeviceConn.cpp) and locate its bulk IN/OUT pipes, or open
 * a /dev/cu.* serial device with termios.  Returns NULL on failure and fills
 * error_text when supplied.
 */
SpftUsbHandle *spft_usb_open(const char *service_path, char *error_text, size_t error_size);
void spft_usb_close(SpftUsbHandle *handle);

/* Baud rate used by the next spft_usb_open() call for a /dev/cu.* path. */
void spft_usb_set_serial_baudrate(unsigned baudrate);

/*
 * Return the IOUSBHost "USBSpeed" connection speed for an opened USB device
 * (tIOUSBHostConnectionSpeed: 1 full, 3 high, 4/5/6 SuperSpeed variants), or
 * 0 when the handle is not a USB device or the property cannot be read.
 */
int spft_usb_speed_status(SpftUsbHandle *handle);

/* Return 0 on success, negative on error. */
int spft_usb_bulk_out(SpftUsbHandle *handle, uint8_t endpoint, const void *data,
                      size_t length, size_t *transferred, double timeout_seconds);
int spft_usb_bulk_in(SpftUsbHandle *handle, uint8_t endpoint, void *data,
                     size_t length, size_t *transferred, double timeout_seconds);
int spft_usb_control(SpftUsbHandle *handle, uint8_t bm_request_type, uint8_t b_request,
                     uint16_t w_value, uint16_t w_index, void *data, uint16_t length,
                     size_t *transferred, double timeout_seconds);

/*
 * MTK BROM USB handshake: send A0 0A 50 05 one byte at a time and expect an
 * echo on each step.  Some USB targets return the inverted byte (UART-style)
 * while newer USB BROM/preloader targets echo the same byte; both are accepted.
 * Returns 0 when the device answers, negative otherwise.
 */
int spft_brom_handshake(SpftUsbHandle *handle, int retries);

/* Last diagnostic text from spft_brom_handshake()/spft_usb_bulk_*(). */
const char *spft_brom_last_handshake_error(void);
const char *spft_usb_last_error(void);

/* Higher-level BROM protocol helpers (implemented in UsbTransport.mm). */
int spft_brom_get_hw_code(SpftUsbHandle *handle, uint16_t *hw_code,
                          uint16_t *hw_version);
int spft_brom_get_hw_sw_ver(SpftUsbHandle *handle, uint16_t *hw_sub_code,
                            uint16_t *hw_version, uint16_t *sw_version);
int spft_brom_read32_words(SpftUsbHandle *handle, uint32_t address,
                           uint32_t *words, uint32_t dword_count);
int spft_brom_write32_words(SpftUsbHandle *handle, uint32_t address,
                            const uint32_t *words, uint32_t dword_count);
int spft_brom_send_da(SpftUsbHandle *handle, uint32_t address,
                      const void *data, size_t length, uint32_t sig_len,
                      uint16_t hw_code,
                      int (*sla_challenge)(void *, const unsigned char *,
                                           unsigned int, unsigned char **,
                                           unsigned int *) = nullptr,
                      void *sla_usr_arg = nullptr,
                      int (*sla_end)(void *, unsigned char *) = nullptr);
int spft_brom_jump_da(SpftUsbHandle *handle, uint32_t address);
int spft_brom_da_sync(SpftUsbHandle *handle, uint32_t log_level, uint32_t log_channel);
int spft_brom_get_chip_id(SpftUsbHandle *handle, uint16_t values[5]);
int spft_brom_get_da_version(SpftUsbHandle *handle, char *out,
                             size_t capacity, size_t *out_len);
int spft_brom_get_connection_agent(SpftUsbHandle *handle, char *out,
                                   size_t capacity, size_t *out_len);
int spft_brom_get_emmc_info(SpftUsbHandle *handle, uint32_t *type,
                            uint32_t *block_size, uint64_t sizes[8],
                            uint32_t cid[4], uint64_t *fwver);
int spft_brom_get_ufs_info(SpftUsbHandle *handle, uint32_t *type,
                           uint64_t sizes[3], uint32_t cid[4]);
int spft_brom_get_nand_info(SpftUsbHandle *handle, uint32_t *type,
                            uint32_t *page_size, uint32_t *block_size,
                            uint32_t *spare_size, uint64_t *total_size,
                            uint64_t *available_size, uint8_t *bmt_exist,
                            uint8_t nand_id[12]);
int spft_brom_get_nor_info(SpftUsbHandle *handle, uint32_t *type,
                           uint32_t *page_size, uint64_t *available_size);
int spft_brom_get_ram_info(SpftUsbHandle *handle, uint32_t *sram_type,
                           uint64_t *sram_base, uint64_t *sram_size,
                           uint32_t *dram_type, uint64_t *dram_base,
                           uint64_t *dram_size);
int spft_brom_read_data(SpftUsbHandle *handle, uint32_t storage,
                        uint32_t partition, uint64_t address, uint64_t length,
                        int (*sink)(void *context, const unsigned char *data,
                                    size_t length),
                        void *context);
int spft_brom_write_data(SpftUsbHandle *handle, uint32_t storage,
                         uint32_t partition, uint64_t address,
                         const unsigned char *data, uint64_t length);
int spft_brom_write_data_progress(SpftUsbHandle *handle, uint32_t storage,
                                  uint32_t partition, uint64_t address,
                                  const unsigned char *data, uint64_t length,
                                  void (*progress)(void *, uint64_t),
                                  void *progress_context);
int spft_brom_download_image(SpftUsbHandle *handle, const char *partition_name,
                             const unsigned char *data, uint64_t length,
                             void (*progress)(void *, uint64_t),
                             void *progress_context);
int spft_brom_write_image61(SpftUsbHandle *handle, uint32_t partition,
                            uint64_t address, const unsigned char *data,
                            uint64_t length, uint32_t image_index,
                            uint32_t image_flags,
                            void (*progress)(void *, uint64_t),
                            void *progress_context);
int spft_brom_download_bootloader(SpftUsbHandle *handle,
                                  uint32_t storage_type,
                                  const unsigned char *key_hash,
                                  const void *images, size_t image_count);
int spft_brom_check_sec_info(SpftUsbHandle *handle);
int spft_brom_format(SpftUsbHandle *handle, uint32_t storage,
                     uint32_t partition, uint64_t address, uint64_t length,
                     uint32_t erase_flag = 0);
int spft_brom_format_partition(SpftUsbHandle *handle, const char *partition_name);
int spft_brom_set_reset_key(SpftUsbHandle *handle, uint32_t reset_key);
int spft_brom_set_checksum_level(SpftUsbHandle *handle, uint32_t level);
int spft_brom_xflash_shutdown(SpftUsbHandle *handle, uint32_t mode);
int spft_brom_xflash_finish_download(SpftUsbHandle *handle);
int spft_brom_init_ext_ram(SpftUsbHandle *handle, const void *emi, size_t length);
int spft_brom_boot_to(SpftUsbHandle *handle, uint64_t address,
                      const void *data, uint64_t length);
int spft_brom_get_sla_status(SpftUsbHandle *handle, uint32_t *enabled);
int spft_brom_get_packet_length(SpftUsbHandle *handle, uint32_t *write_length,
                                uint32_t *read_length);
int spft_brom_device_ctrl_query(SpftUsbHandle *handle, uint32_t control);
int spft_brom_post_boot_ctrl(SpftUsbHandle *handle);
int spft_brom_device_ctrl_no_payload(SpftUsbHandle *handle, uint32_t control);
int spft_brom_format_begin(SpftUsbHandle *handle);
int spft_brom_read_partition_table(SpftUsbHandle *handle,
                                   const char *partition_name,
                                   unsigned char *buffer, size_t capacity,
                                   size_t *out_length);
int spft_brom_get_dev_fw_info(SpftUsbHandle *handle,
                              unsigned char challenge[16]);
int spft_brom_set_remote_sec_policy(SpftUsbHandle *handle,
                                    const unsigned char *signature,
                                    size_t length);
int spft_brom_memory_test(SpftUsbHandle *handle, uint32_t memory_device,
                          uint64_t start_addr, uint64_t size,
                          uint32_t memory_io, uint32_t test_method,
                          uint32_t test_pattern, unsigned char *dump_buf,
                          const SpftMemoryTestCallbacks *callbacks,
                          SpftMemoryTestResult *result, int *stop_flag);
int spft_brom_check_battery(SpftUsbHandle *handle, uint32_t *voltage_mv);
int spft_brom_switch_usb_speed(SpftUsbHandle *handle);
int spft_brom_enable_watchdog(SpftUsbHandle *handle, uint32_t timeout_ms,
                              uint32_t flags);
int spft_brom_read_flash_info(SpftUsbHandle *handle, uint8_t storage,
                              uint8_t *version, unsigned char *raw,
                              size_t raw_capacity);
int spft_brom_write_cust_flash_info(SpftUsbHandle *handle, uint8_t storage,
                                    const unsigned char *data, size_t length);
int spft_brom_otp_get_size(SpftUsbHandle *handle, uint8_t storage,
                           uint32_t *size);
int spft_brom_otp_check_device(SpftUsbHandle *handle, uint8_t storage);
int spft_brom_otp_read(SpftUsbHandle *handle, uint8_t storage,
                       uint32_t offset, uint32_t length,
                       unsigned char *data, uint64_t block_number);
int spft_brom_otp_write(SpftUsbHandle *handle, uint8_t storage,
                        uint32_t offset, uint32_t length,
                        const unsigned char *data, uint64_t block_number);
int spft_brom_otp_lock_check(SpftUsbHandle *handle, uint8_t storage,
                             uint64_t block_number, uint32_t *status);
int spft_brom_otp_lock(SpftUsbHandle *handle, uint8_t storage,
                       uint64_t block_number);
int spft_brom_rehabilitate(SpftUsbHandle *handle, uint32_t device_status);
int spft_brom_setup_usb_dl_ex(SpftUsbHandle *handle, uint8_t enable_hs,
                              uint16_t pid, uint16_t vid);
int spft_brom_disable_emmc_hw_reset_pin(SpftUsbHandle *handle);
int spft_brom_set_emmc_hw_reset_pin(SpftUsbHandle *handle, uint32_t value);
int spft_brom_read_imei_pid_swv(SpftUsbHandle *handle, unsigned char *imei,
                                unsigned char *pid, unsigned char *swv);
int spft_brom_get_pl_sec_version(SpftUsbHandle *handle, uint32_t *bl_sec_version);
/* Legacy PL challenge enable (0xE3 -> 0x1C -> 16-bit zero status), then
 * raw challenge data I/O.  Recovered from v1 0x100d0690 / 0x100d0880. */
int spft_brom_enable_pl_challenge(SpftUsbHandle *handle);
int spft_brom_pl_challenge_write(SpftUsbHandle *handle,
                                 const unsigned char *data, size_t length);
int spft_brom_pl_challenge_read(SpftUsbHandle *handle, unsigned char *data,
                                size_t length, size_t *actual_length);
int spft_brom_get_rpmb_status(SpftUsbHandle *handle, uint32_t *rpmb_status);
int spft_brom_change_uart_speed(SpftUsbHandle *handle, uint8_t baudrate_id,
                                uint8_t full_sync_count,
                                SpftHighSpeedBaudrateCallback callback,
                                void *callback_arg);
int spft_brom_relay_da(SpftUsbHandle *handle);
int spft_brom_enable_dram(SpftUsbHandle *handle, uint32_t dram_version,
                          const uint8_t *configuration,
                          uint32_t configuration_length,
                          uint32_t apply_word, void *out_info);
int spft_brom_update_flash_tool_cfg(SpftUsbHandle *handle, uint32_t config);
int spft_brom_post_process(SpftUsbHandle *handle,
                           SpftPostProcessInitCallback init_cb,
                           void *init_context,
                           SpftPostProcessCallback progress_cb,
                           void *progress_context);
/* XFlash raw efuse helpers (READ_EFUSE 0x01000F / WRITE_EFUSE 0x01000E).
 * FlashTool_ReadEfuseAll_Ex uses the separate BROM READ32 (0xD1) path;
 * FlashTool_WriteEfuseAll_Ex is still a placeholder. */
int spft_brom_read_efuse_raw(SpftUsbHandle *handle, unsigned char *out,
                             size_t capacity, size_t *out_len);
int spft_brom_write_efuse_raw(SpftUsbHandle *handle,
                              const unsigned char *data, size_t length);

#ifdef __cplusplus
}
#endif

#endif
