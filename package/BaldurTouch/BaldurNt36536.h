// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C11 Novatek NT36536 host-download SPI touch & Lenovo Tab Pen Plus (AP500U) protocol.
// Verified against TB323FU (baldur) patches 0025, 0027 (RESET_STATE_REK + portrait no swap_xy),
// and 0143 (pen report format 0x01 and 0x02).
#ifndef BALDUR_NT36536_H
#define BALDUR_NT36536_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "BaldurTouch.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_NVT_POINT_DATA_LEN     108u
#define BALDUR_NVT_XFER_CHUNK         4096u
#define BALDUR_NVT_MAX_PARTITIONS     32u

/* Verified NT36536 hardware register addresses (nt36xxx_mem_map.h) */
#define BALDUR_NVT_CHIP_VER_TRIM_ADDR 0x1FB104u
#define BALDUR_NVT_SWRST_SIF_ADDR     0x1FB43Eu
#define BALDUR_NVT_ENB_CASC_ADDR      0x1FB12Cu
#define BALDUR_NVT_EVENT_BUF_ADDR     0x130900u
#define BALDUR_NVT_BOOT_RDY_ADDR      0x1FB50Du
#define BALDUR_NVT_TX_AUTO_COPY_EN    0x1FC825u
#define BALDUR_NVT_SPI_DMA_TX_INFO    0x1FC814u
#define BALDUR_NVT_ILM_DES_ADDR       0x1FCC30u
#define BALDUR_NVT_ILM_LENGTH_ADDR    0x1FCC34u
#define BALDUR_NVT_G_ILM_CRC_ADDR     0x1FCC38u
#define BALDUR_NVT_DLM_DES_ADDR       0x1FCC40u
#define BALDUR_NVT_DLM_LENGTH_ADDR    0x1FCC44u
#define BALDUR_NVT_G_DLM_CRC_ADDR     0x1FCC48u
#define BALDUR_NVT_R_ILM_CRC_ADDR     0x1FCC7Cu
#define BALDUR_NVT_R_DLM_CRC_ADDR     0x1FCC80u
#define BALDUR_NVT_DMA_CRC_EN_ADDR    0x1FB51Bu
#define BALDUR_NVT_BLD_CRC_FLAG_ADDR  0x1FB532u

#define BALDUR_NVT_EVENT_HOST_CMD     0x50u
#define BALDUR_NVT_EVENT_HANDSHAKE    0x51u
#define BALDUR_NVT_EVENT_RESET_STATE  0x60u
#define BALDUR_NVT_EVENT_FWINFO       0x78u

#define BALDUR_NVT_RESET_STATE_INIT   0xA0u
#define BALDUR_NVT_RESET_STATE_REK    0xA1u
#define BALDUR_NVT_RESET_STATE_MAX    0xAFu

struct baldur_nvt_spi_ops {
    void *ctx;
    int  (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void (*delay_ms)(void *ctx, uint32_t ms);
};

struct baldur_nvt_partition {
    uint32_t bin_addr;
    uint32_t sram_addr;
    uint32_t size;
    uint32_t crc;
};

struct baldur_nvt_dev {
    struct baldur_nvt_spi_ops ops;
    uint8_t  trim_id[6];
    bool     is_cascade;
    bool     cascade_2nd_hdr;
    uint8_t  fw_ver;
    uint16_t pid;
    uint16_t abs_x_max;
    uint16_t abs_y_max;
    uint8_t  x_num;
    uint8_t  y_num;
    uint32_t partition_count;
    struct baldur_nvt_partition parts[BALDUR_NVT_MAX_PARTITIONS];
    /* Caller-supplied scratch buffers (each >= BALDUR_NVT_XFER_CHUNK + 8 bytes). */
    uint8_t *tx_buf;
    uint8_t *rx_buf;
};

int  baldur_nvt_spi_write(struct baldur_nvt_dev *dev, const uint8_t *buf, size_t len);
int  baldur_nvt_spi_read(struct baldur_nvt_dev *dev, uint8_t *buf, size_t len);
int  baldur_nvt_set_page(struct baldur_nvt_dev *dev, uint32_t addr);
int  baldur_nvt_write_addr(struct baldur_nvt_dev *dev, uint32_t addr, uint8_t val);
void baldur_nvt_bootloader_reset(struct baldur_nvt_dev *dev);
void baldur_nvt_sw_reset_idle(struct baldur_nvt_dev *dev);

/* Probe NT36536 chip trim ID (returns 0 on NT36536 match). */
int  baldur_nvt_probe_chip(struct baldur_nvt_dev *dev);

/* Host-download novatek_ts_fw.bin into NT36536 SRAM, verify HW CRC,
 * wait for RESET_STATE_INIT AND RESET_STATE_REK (TB323FU patch 0027),
 * and read FW info (19040 x 30400). */
int  baldur_nvt_host_download(struct baldur_nvt_dev *dev, const uint8_t *fw, size_t fw_size);
int  baldur_nvt_get_fw_info(struct baldur_nvt_dev *dev);

/* Read and parse one NT36536 touch + pen report.
 * Returns: 0 = parsed ok, 1 = needs FW WDT recovery, <0 = SPI/ESD error. */
int  baldur_nvt_read_frame(struct baldur_nvt_dev *dev, struct baldur_touch_frame *out);

/* Build HID reports from parsed touch/pen state. */
void baldur_nvt_encode_touch_hid(const struct baldur_touch_frame *frame,
                                 uint16_t scan_time,
                                 uint8_t out[BALDUR_HID_TOUCH_RPT_LEN]);
void baldur_nvt_encode_pen_hid(const struct baldur_pen_state *pen,
                               uint8_t out[BALDUR_HID_PEN_RPT_LEN]);

/* R166 pure-C TLMM rising-edge latch scheduling, lift confirmation, exact dedup, and 64-sample rate ring. */
enum nvt_reason {
    NVT_BAD = -1,
    NVT_WAIT = 0,
    NVT_EDGE,
    NVT_CONFIRM,
    NVT_FALLBACK
};

struct nvt_rate {
    uint64_t t[64];
    unsigned head;
    unsigned n;
};

uint32_t nvt_latch_cfg(uint32_t old_cfg);
int      nvt_due(uint32_t sts, uint64_t now_us, uint64_t confirm_us, uint64_t fallback_us);
int      nvt_read_due(struct baldur_nvt_dev *dev, struct baldur_touch_frame *out,
                      int why, void (*ack)(void *, uint32_t));
bool     nvt_defer_lift(bool was_live, unsigned count, uint64_t now_us, uint64_t *due_us);
bool     nvt_prepare_direct(const struct baldur_touch_frame *in,
                            const struct baldur_touch_frame *prev,
                            struct baldur_touch_frame *next,
                            struct baldur_touch_frame *packet);
void     nvt_rate_push(struct nvt_rate *r, uint64_t us);
uint32_t nvt_rate_get(const struct nvt_rate *r, uint64_t now_us,
                      uint64_t *avg_us, uint64_t *maxdt_us);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_NT36536_H */
