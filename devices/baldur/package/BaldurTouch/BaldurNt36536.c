// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C11 Novatek NT36536 host-download SPI touch & AP500U stylus protocol.
#include "BaldurNt36536.h"

#include <string.h>

static inline uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t nvt_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t words = (len + 4u) / 4u;
    for (size_t i = 0; i < words; i++) {
        uint32_t w = rd_le32(data + i * 4u);
        crc ^= w;
        for (unsigned j = 0; j < 32u; j++) {
            if (crc & 0x80000000u) {
                crc = (crc << 1) ^ 0x04C11DB7u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

int baldur_nvt_spi_write(struct baldur_nvt_dev *dev, const uint8_t *buf, size_t len)
{
    if (!dev || !dev->ops.xfer || !dev->tx_buf || !buf || len == 0 ||
        len > BALDUR_NVT_XFER_CHUNK + 4u) {
        return -22;
    }
    memcpy(dev->tx_buf, buf, len);
    dev->tx_buf[0] = (uint8_t)(dev->tx_buf[0] | 0x80u);
    for (int retry = 0; retry < 5; retry++) {
        if (dev->ops.xfer(dev->ops.ctx, dev->tx_buf, NULL, len) == 0) {
            return 0;
        }
    }
    return -5;
}

int baldur_nvt_spi_read(struct baldur_nvt_dev *dev, uint8_t *buf, size_t len)
{
    if (!dev || !dev->ops.xfer || !dev->tx_buf || !dev->rx_buf || !buf || len < 2u ||
        len > BALDUR_NVT_XFER_CHUNK + 4u) {
        return -22;
    }
    /* Novatek SPI read: 1 address byte (MSB=0) + 1 dummy byte + (len-1) payload bytes. */
    size_t total = len + 1u;
    memset(dev->tx_buf, 0, total);
    dev->tx_buf[0] = (uint8_t)(buf[0] & 0x7Fu);
    for (int retry = 0; retry < 5; retry++) {
        if (dev->ops.xfer(dev->ops.ctx, dev->tx_buf, dev->rx_buf, total) == 0) {
            memcpy(buf + 1, dev->rx_buf + 2, len - 1u);
            return 0;
        }
    }
    return -5;
}

int baldur_nvt_set_page(struct baldur_nvt_dev *dev, uint32_t addr)
{
    uint8_t cmd[3];
    cmd[0] = 0xFFu;
    cmd[1] = (uint8_t)((addr >> 15) & 0xFFu);
    cmd[2] = (uint8_t)((addr >> 7) & 0xFFu);
    return baldur_nvt_spi_write(dev, cmd, sizeof(cmd));
}

int baldur_nvt_write_addr(struct baldur_nvt_dev *dev, uint32_t addr, uint8_t val)
{
    int rc = baldur_nvt_set_page(dev, addr);
    if (rc != 0) {
        return rc;
    }
    uint8_t cmd[2];
    cmd[0] = (uint8_t)(addr & 0x7Fu);
    cmd[1] = val;
    return baldur_nvt_spi_write(dev, cmd, sizeof(cmd));
}

void baldur_nvt_bootloader_reset(struct baldur_nvt_dev *dev)
{
    (void)baldur_nvt_write_addr(dev, BALDUR_NVT_SWRST_SIF_ADDR, 0x69u);
    if (dev->ops.delay_ms) {
        dev->ops.delay_ms(dev->ops.ctx, 5u);
    }
}

void baldur_nvt_sw_reset_idle(struct baldur_nvt_dev *dev)
{
    (void)baldur_nvt_write_addr(dev, BALDUR_NVT_SWRST_SIF_ADDR, 0xAAu);
    if (dev->ops.delay_ms) {
        dev->ops.delay_ms(dev->ops.ctx, 15u);
    }
}

int baldur_nvt_probe_chip(struct baldur_nvt_dev *dev)
{
    if (!dev) {
        return -22;
    }
    uint8_t buf[8];
    for (int retry = 0; retry < 5; retry++) {
        baldur_nvt_bootloader_reset(dev);
        if (baldur_nvt_set_page(dev, BALDUR_NVT_CHIP_VER_TRIM_ADDR) != 0) {
            continue;
        }
        memset(buf, 0, sizeof(buf));
        buf[0] = (uint8_t)(BALDUR_NVT_CHIP_VER_TRIM_ADDR & 0x7Fu);
        if (baldur_nvt_spi_write(dev, buf, 7u) != 0) {
            continue;
        }
        memset(buf, 0, sizeof(buf));
        buf[0] = (uint8_t)(BALDUR_NVT_CHIP_VER_TRIM_ADDR & 0x7Fu);
        if (baldur_nvt_spi_read(dev, buf, 7u) != 0) {
            continue;
        }
        memcpy(dev->trim_id, buf + 1, 6u);
        /* NT36536 trim signatures: {0x14,*,*,0x23,0x65,0x03} or {0x15,0x0E,*,0x23,0x65,0x03}
         * or general Novatek TDDI {*,*,*,0x23/0x32,0x65,0x03}. */
        bool match_36536 = (dev->trim_id[3] == 0x23u && dev->trim_id[4] == 0x65u &&
                            dev->trim_id[5] == 0x03u &&
                            (dev->trim_id[0] == 0x14u ||
                             (dev->trim_id[0] == 0x15u && dev->trim_id[1] == 0x0Eu)));
        bool match_36532 = (dev->trim_id[3] == 0x32u && dev->trim_id[4] == 0x65u &&
                            dev->trim_id[5] == 0x03u);
        if (match_36536 || match_36532) {
            /* Check cascade mode bit at 0x1FB12C bit 0. */
            if (baldur_nvt_set_page(dev, BALDUR_NVT_ENB_CASC_ADDR) == 0) {
                uint8_t cb[2] = {(uint8_t)(BALDUR_NVT_ENB_CASC_ADDR & 0x7Fu), 0};
                if (baldur_nvt_spi_read(dev, cb, 2u) == 0) {
                    dev->is_cascade = (cb[1] & 0x01u) != 0;
                }
            }
            dev->abs_x_max = BALDUR_TOUCH_DEFAULT_X_MAX;
            dev->abs_y_max = BALDUR_TOUCH_DEFAULT_Y_MAX;
            return 0;
        }
        if (dev->ops.delay_ms) {
            dev->ops.delay_ms(dev->ops.ctx, 10u);
        }
    }
    return -19;
}

static int nvt_find_need_write_size(const uint8_t *fw, size_t fw_size, size_t *out_size)
{
    if (fw_size < 4096u) {
        return -22;
    }
    for (size_t off = fw_size; off >= 4096u; off -= 4096u) {
        if (off >= 3u) {
            const uint8_t *tag = fw + off - 3u;
            if ((tag[0] == 'N' && tag[1] == 'V' && tag[2] == 'T') ||
                (tag[0] == 'M' && tag[1] == 'O' && tag[2] == 'D')) {
                *out_size = off;
                return 0;
            }
        }
    }
    /* Fallback: full firmware size when end tag is absent on stripped binaries. */
    *out_size = fw_size;
    return 0;
}

static int nvt_parse_bin_header(struct baldur_nvt_dev *dev, const uint8_t *fw, size_t fw_size)
{
    if (fw_size < 0x100u) {
        return -22;
    }
    uint32_t end = rd_le32(fw);
    if (end < 0x30u || end > fw_size) {
        return -22;
    }
    uint32_t pos = 0x30u;
    while (pos + 0x10u <= end) {
        if (rd_le32(fw + pos + 4u) != 0u && rd_le32(fw + pos + 8u) == 0u) {
            end = pos + 0x10u;
            break;
        }
        pos += 0x10u;
    }
    uint32_t info_sec_num = (end > 0x30u) ? ((end - 0x30u) / 0x10u) : 0u;
    dev->cascade_2nd_hdr = ((fw[0x20] & 0x02u) != 0u);
    if (dev->cascade_2nd_hdr) {
        info_sec_num += 1u;
        end *= 2u;
        if (end > fw_size) {
            return -22;
        }
    }
    uint8_t ovly_info = (uint8_t)((fw[0x28] & 0x10u) >> 4);
    uint8_t ovly_sec_num = ovly_info ? (uint8_t)(fw[0x28] & 0x0Fu) : 0u;
    uint32_t total = 2u + info_sec_num + ovly_sec_num;
    if (total > BALDUR_NVT_MAX_PARTITIONS) {
        return -28;
    }

    dev->partition_count = total;
    bool found_hdr = false;
    for (uint32_t list = 0; list < total; list++) {
        struct baldur_nvt_partition *p = &dev->parts[list];
        if (list < 2u) {
            p->bin_addr  = rd_le32(fw + list * 12u);
            p->sram_addr = rd_le32(fw + 4u + list * 12u);
            p->size      = rd_le32(fw + 8u + list * 12u);
            if ((uint64_t)p->bin_addr + (uint64_t)p->size + 4u > fw_size) {
                return -22;
            }
            p->crc = nvt_crc32(fw + p->bin_addr, p->size);
        } else if (list < 2u + info_sec_num) {
            uint32_t off = found_hdr && dev->cascade_2nd_hdr
                           ? (end - 0x10u)
                           : (0x30u + 0x10u * (list - 2u));
            if (off + 0x10u > fw_size) {
                return -22;
            }
            p->sram_addr = rd_le32(fw + off);
            p->size      = rd_le32(fw + off + 4u);
            p->bin_addr  = rd_le32(fw + off + 8u);
            p->crc       = rd_le32(fw + off + 12u);
            if (p->bin_addr < end && p->size != 0u) {
                found_hdr = true;
            }
        } else {
            uint32_t off = dev->parts[1].bin_addr + 0x10u * (list - 2u - info_sec_num);
            if (off + 0x10u > fw_size) {
                return -22;
            }
            p->sram_addr = rd_le32(fw + off);
            p->size      = rd_le32(fw + off + 4u);
            p->bin_addr  = rd_le32(fw + off + 8u);
            p->crc       = rd_le32(fw + off + 12u);
        }
        if ((uint64_t)p->bin_addr + (uint64_t)p->size > fw_size) {
            return -22;
        }
    }
    return 0;
}

static void nvt_set_bld_crc_bank(struct baldur_nvt_dev *dev,
                                 uint32_t des_addr, uint32_t sram_addr,
                                 uint32_t len_addr, uint32_t size,
                                 uint32_t g_crc_addr, uint32_t crc)
{
    uint8_t buf[6];
    (void)baldur_nvt_set_page(dev, des_addr);
    buf[0] = (uint8_t)(des_addr & 0x7Fu);
    buf[1] = (uint8_t)(sram_addr & 0xFFu);
    buf[2] = (uint8_t)((sram_addr >> 8) & 0xFFu);
    buf[3] = (uint8_t)((sram_addr >> 16) & 0xFFu);
    (void)baldur_nvt_spi_write(dev, buf, 4u);

    buf[0] = (uint8_t)(len_addr & 0x7Fu);
    buf[1] = (uint8_t)(size & 0xFFu);
    buf[2] = (uint8_t)((size >> 8) & 0xFFu);
    buf[3] = (uint8_t)((size >> 16) & 0xFFu);
    (void)baldur_nvt_spi_write(dev, buf, 4u);

    buf[0] = (uint8_t)(g_crc_addr & 0x7Fu);
    buf[1] = (uint8_t)(crc & 0xFFu);
    buf[2] = (uint8_t)((crc >> 8) & 0xFFu);
    buf[3] = (uint8_t)((crc >> 16) & 0xFFu);
    buf[4] = (uint8_t)((crc >> 24) & 0xFFu);
    (void)baldur_nvt_spi_write(dev, buf, 5u);
}

static int nvt_write_sram(struct baldur_nvt_dev *dev, const uint8_t *fw,
                          uint32_t sram_addr, uint32_t size, uint32_t bin_addr)
{
    uint8_t *chunk = dev->rx_buf; /* Safe: spi_write copies into dev->tx_buf only. */
    while (size > 0u) {
        uint32_t n = size < BALDUR_NVT_XFER_CHUNK ? size : BALDUR_NVT_XFER_CHUNK;
        int rc = baldur_nvt_set_page(dev, sram_addr);
        if (rc != 0) {
            return rc;
        }
        chunk[0] = (uint8_t)(sram_addr & 0x7Fu);
        memcpy(chunk + 1u, fw + bin_addr, n);
        rc = baldur_nvt_spi_write(dev, chunk, n + 1u);
        if (rc != 0) {
            return rc;
        }
        sram_addr += n;
        bin_addr  += n;
        size      -= n;
    }
    return 0;
}

static int nvt_wait_tx_auto_copy(struct baldur_nvt_dev *dev)
{
    uint8_t buf[2];
    for (int i = 0; i < 200; i++) {
        (void)baldur_nvt_set_page(dev, BALDUR_NVT_TX_AUTO_COPY_EN);
        buf[0] = (uint8_t)(BALDUR_NVT_TX_AUTO_COPY_EN & 0x7Fu);
        buf[1] = 0xFFu;
        if (baldur_nvt_spi_read(dev, buf, 2u) == 0 && buf[1] == 0x00u) {
            return 0;
        }
        if (dev->ops.delay_ms) {
            dev->ops.delay_ms(dev->ops.ctx, 1u);
        }
    }
    return -110;
}

static int nvt_check_fw_reset_state(struct baldur_nvt_dev *dev, uint8_t min_state)
{
    uint8_t buf[6];
    int max_retries = (min_state == BALDUR_NVT_RESET_STATE_INIT) ? 15 : 60;
    (void)baldur_nvt_set_page(dev, BALDUR_NVT_EVENT_BUF_ADDR);
    for (int retry = 0; retry < max_retries; retry++) {
        memset(buf, 0, sizeof(buf));
        buf[0] = BALDUR_NVT_EVENT_RESET_STATE;
        if (baldur_nvt_spi_read(dev, buf, sizeof(buf)) == 0) {
            if (buf[1] >= min_state && buf[1] <= BALDUR_NVT_RESET_STATE_MAX) {
                return 0;
            }
        }
        if (dev->ops.delay_ms) {
            dev->ops.delay_ms(dev->ops.ctx, 10u);
        }
    }
    return -110;
}

int baldur_nvt_get_fw_info(struct baldur_nvt_dev *dev)
{
    uint8_t buf[40];
    for (int retry = 0; retry < 4; retry++) {
        (void)baldur_nvt_set_page(dev, BALDUR_NVT_EVENT_BUF_ADDR);
        memset(buf, 0, sizeof(buf));
        buf[0] = BALDUR_NVT_EVENT_FWINFO;
        if (baldur_nvt_spi_read(dev, buf, 39u) == 0 &&
            (uint8_t)(buf[1] + buf[2]) == 0xFFu) {
            dev->fw_ver    = buf[1];
            dev->x_num     = buf[3];
            dev->y_num     = buf[4];
            uint16_t xmax  = (uint16_t)(((uint16_t)buf[5] << 8) | buf[6]);
            uint16_t ymax  = (uint16_t)(((uint16_t)buf[7] << 8) | buf[8]);
            dev->pid       = (uint16_t)(((uint16_t)buf[36] << 8) | buf[35]);
            if (xmax >= 1000u && xmax <= 40000u && ymax >= 1000u && ymax <= 40000u) {
                dev->abs_x_max = xmax;
                dev->abs_y_max = ymax;
            }
            return 0;
        }
        if (dev->ops.delay_ms) {
            dev->ops.delay_ms(dev->ops.ctx, 10u);
        }
    }
    dev->abs_x_max = BALDUR_TOUCH_DEFAULT_X_MAX;
    dev->abs_y_max = BALDUR_TOUCH_DEFAULT_Y_MAX;
    return -5;
}

static uint8_t g_nvt_pen_2x = 0u;

int baldur_nvt_host_download(struct baldur_nvt_dev *dev, const uint8_t *fw, size_t fw_size)
{
    if (!dev || !fw || fw_size < 4096u) {
        return -22;
    }
    size_t need_size = 0;
    int rc = nvt_find_need_write_size(fw, fw_size, &need_size);
    if (rc != 0) {
        return rc;
    }
    size_t ver_off = need_size - 4096u;
    if (ver_off + 1u < fw_size && (uint8_t)(fw[ver_off] + fw[ver_off + 1u]) != 0xFFu) {
        return -8;
    }
    rc = nvt_parse_bin_header(dev, fw, fw_size);
    if (rc != 0) {
        return rc;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        baldur_nvt_bootloader_reset(dev);

        /* Program ILM + DLM HW CRC banks (NT36536 uses HWCRC_LEN_3Bytes). */
        nvt_set_bld_crc_bank(dev, BALDUR_NVT_ILM_DES_ADDR, dev->parts[0].sram_addr,
                             BALDUR_NVT_ILM_LENGTH_ADDR, dev->parts[0].size,
                             BALDUR_NVT_G_ILM_CRC_ADDR, dev->parts[0].crc);
        nvt_set_bld_crc_bank(dev, BALDUR_NVT_DLM_DES_ADDR, dev->parts[1].sram_addr,
                             BALDUR_NVT_DLM_LENGTH_ADDR, dev->parts[1].size,
                             BALDUR_NVT_G_DLM_CRC_ADDR, dev->parts[1].crc);

        if (dev->cascade_2nd_hdr) {
            /* NT36536 auto-copy mode CHECK_TX_AUTO_COPY_EN writes 0x56. */
            (void)baldur_nvt_write_addr(dev, BALDUR_NVT_TX_AUTO_COPY_EN, 0x56u);
        }

        rc = 0;
        for (uint32_t i = 0; i < dev->partition_count; i++) {
            if (dev->parts[i].size == 0u) {
                continue;
            }
            uint32_t write_len = dev->parts[i].size + 1u;
            if ((uint64_t)dev->parts[i].bin_addr + (uint64_t)write_len > fw_size) {
                write_len = dev->parts[i].size;
            }
            rc = nvt_write_sram(dev, fw, dev->parts[i].sram_addr, write_len, dev->parts[i].bin_addr);
            if (rc != 0) {
                break;
            }
        }
        if (rc != 0) {
            continue;
        }
        if (dev->cascade_2nd_hdr) {
            rc = nvt_wait_tx_auto_copy(dev);
            if (rc != 0) {
                continue;
            }
        }

        /* Clear reset status & send FW CRC enable (0xAE). */
        (void)baldur_nvt_set_page(dev, BALDUR_NVT_EVENT_BUF_ADDR);
        uint8_t clr[7] = {BALDUR_NVT_EVENT_RESET_STATE, 0, 0, 0, 0, 0, 0};
        (void)baldur_nvt_spi_write(dev, clr, sizeof(clr));
        uint8_t crc_cmd[3] = {BALDUR_NVT_EVENT_HOST_CMD, 0xAEu, 0x00u};
        (void)baldur_nvt_spi_write(dev, crc_cmd, sizeof(crc_cmd));

        /* Assert BOOT_RDY. */
        (void)baldur_nvt_write_addr(dev, BALDUR_NVT_BOOT_RDY_ADDR, 1u);
        if (dev->ops.delay_ms) {
            dev->ops.delay_ms(dev->ops.ctx, 5u);
        }

        /* Wait for RESET_STATE_INIT (0xA0), then MANDATORY TB323FU patch 0027
         * wait for RESET_STATE_REK (0xA1..0xAF) so the IC leaves silent state! */
        rc = nvt_check_fw_reset_state(dev, BALDUR_NVT_RESET_STATE_INIT);
        if (rc != 0) {
            continue;
        }
        rc = nvt_check_fw_reset_state(dev, BALDUR_NVT_RESET_STATE_REK);
        if (rc != 0) {
            continue;
        }
        rc = baldur_nvt_get_fw_info(dev);
        if (rc != 0) {
            continue;
        }
        rc = baldur_nvt_set_page(dev, BALDUR_NVT_EVENT_BUF_ADDR);
        if (rc != 0) {
            continue;
        }
        g_nvt_pen_2x = 0u;
        return 0;
    }
    return rc ? rc : -5;
}

int baldur_nvt_read_frame(struct baldur_nvt_dev *dev, struct baldur_touch_frame *out)
{
    if (!dev || !out) {
        return -22;
    }
    memset(out, 0, sizeof(*out));

    uint8_t pt[BALDUR_NVT_POINT_DATA_LEN + 2u];
    memset(pt, 0, sizeof(pt));
    pt[0] = 0x00u;
    if (baldur_nvt_spi_read(dev, pt, BALDUR_NVT_POINT_DATA_LEN + 1u) != 0) {
        return -5;
    }

    /* Check WDT reset signature (all 0xFD or 0xFE in bytes [1..6]). */
    uint32_t wdt_cnt = 0;
    uint32_t esd_cnt = 0;
    for (uint32_t i = 1u; i <= 6u; i++) {
        if (pt[i] == 0xFDu || pt[i] == 0xFEu) {
            wdt_cnt++;
        }
        if (pt[i] == 0x77u) {
            esd_cnt++;
        }
    }
    if (wdt_cnt == 6u) {
        return 1; /* Request FW recovery */
    }
    if (esd_cnt == 6u) {
        return -11; /* ESD handshake dummy frame */
    }

    uint16_t xmax = dev->abs_x_max ? dev->abs_x_max : BALDUR_TOUCH_DEFAULT_X_MAX;
    uint16_t ymax = dev->abs_y_max ? dev->abs_y_max : BALDUR_TOUCH_DEFAULT_Y_MAX;

    uint8_t count = 0;
    for (uint32_t i = 0; i < BALDUR_TOUCH_MAX_FINGERS; i++) {
        uint32_t pos = 1u + 6u * i;
        uint8_t id = (uint8_t)(pt[pos] >> 3);
        uint8_t status = (uint8_t)(pt[pos] & 0x07u);
        if (id == 0u || id > BALDUR_TOUCH_MAX_FINGERS) {
            continue;
        }
        if (status == 0x01u || status == 0x02u) {
            /* TB323FU portrait panel (patch 0027): NO swap_xy! */
            uint32_t x = ((uint32_t)pt[pos + 1u] << 8) | (uint32_t)pt[pos + 2u];
            uint32_t y = ((uint32_t)pt[pos + 3u] << 8) | (uint32_t)pt[pos + 4u];
            if (x > xmax || y > ymax) {
                continue;
            }
            struct baldur_touch_contact *c = &out->contacts[count];
            c->id     = (uint8_t)(id - 1u);
            c->active = 1u;
            c->x      = (uint16_t)x;
            c->y      = (uint16_t)y;
            c->width  = pt[pos + 5u] ? pt[pos + 5u] : 1u;
            count++;
        }
    }
    out->count = count;

    /* Pen report at point_data[66..78]: TB323FU patch 0143 accepts BOTH 0x01 and 0x02! */
    uint8_t pen_fmt = pt[66];
    if (pen_fmt == 0x01u || pen_fmt == 0x02u) {
        uint32_t px = ((uint32_t)pt[67] << 8) | (uint32_t)pt[68];
        uint32_t py = ((uint32_t)pt[69] << 8) | (uint32_t)pt[70];
        uint32_t pp = ((uint32_t)pt[71] << 8) | (uint32_t)pt[72];
        uint32_t pd = ((uint32_t)pt[75] << 8) | (uint32_t)pt[76];
        uint32_t xmax2 = (uint32_t)xmax * 2u;
        uint32_t ymax2 = (uint32_t)ymax * 2u;
        if (!g_nvt_pen_2x && (px > xmax || py > ymax) && px <= xmax2 && py <= ymax2) {
            g_nvt_pen_2x = 1u;
        }
        if (g_nvt_pen_2x && px <= xmax2 && py <= ymax2) {
            px >>= 1;
            py >>= 1;
        }
        if (px <= xmax && py <= ymax) {
            if (pp > BALDUR_PEN_PRESSURE_MAX) {
                pp = BALDUR_PEN_PRESSURE_MAX;
            }
            out->pen.present  = (pp > 0u || pd > 0u) ? 1u : 0u;
            out->pen.tip      = (pp > 0u) ? 1u : 0u;
            out->pen.btn1     = (uint8_t)(pt[77] & 0x01u);
            out->pen.btn2     = (uint8_t)((pt[77] >> 1) & 0x01u);
            out->pen.x        = (uint16_t)px;
            out->pen.y        = (uint16_t)py;
            out->pen.pressure = (uint16_t)pp;
            out->pen.tilt_x   = (int8_t)pt[73];
            out->pen.tilt_y   = (int8_t)pt[74];
            out->pen.distance = (uint16_t)(pd ? 1u : 0u);
            out->pen_valid    = 1u;
        }
    } else if (pen_fmt == 0x00u || pen_fmt == 0xFFu) {
        memset(&out->pen, 0, sizeof(out->pen));
        out->pen_valid   = 1u;
    }

    return 0;
}

void baldur_nvt_encode_touch_hid(const struct baldur_touch_frame *frame,
                                 uint16_t scan_time,
                                 uint8_t out[BALDUR_HID_TOUCH_RPT_LEN])
{
    memset(out, 0, BALDUR_HID_TOUCH_RPT_LEN);
    out[0] = 1u; /* Report ID 1 */
    uint8_t n = frame->count;
    if (n > BALDUR_TOUCH_MAX_FINGERS) {
        n = BALDUR_TOUCH_MAX_FINGERS;
    }
    for (uint8_t i = 0; i < n; i++) {
        const struct baldur_touch_contact *c = &frame->contacts[i];
        uint8_t *slot = out + 1u + (size_t)i * 6u;
        /* bit0=TipSwitch, bit1=InRange, bit2=Confidence (explicit release keeps Confidence=1) */
        slot[0] = c->active ? 0x07u : 0x04u;
        slot[1] = c->id;
        slot[2] = (uint8_t)(c->x & 0xFFu);
        slot[3] = (uint8_t)((c->x >> 8) & 0xFFu);
        slot[4] = (uint8_t)(c->y & 0xFFu);
        slot[5] = (uint8_t)((c->y >> 8) & 0xFFu);
    }
    out[61] = n;
    out[62] = (uint8_t)(scan_time & 0xFFu);
    out[63] = (uint8_t)((scan_time >> 8) & 0xFFu);
}

void baldur_nvt_encode_pen_hid(const struct baldur_pen_state *pen,
                               uint8_t out[BALDUR_HID_PEN_RPT_LEN])
{
    memset(out, 0, BALDUR_HID_PEN_RPT_LEN);
    out[0] = 1u; /* Report ID 1 on Pen device */
    uint8_t flags = 0;
    if (pen->tip)     flags |= (1u << 0);
    if (pen->btn1)    flags |= (1u << 1);
    if (pen->btn2)    flags |= (1u << 2);
    if (pen->present) flags |= (1u << 3);
    out[1]  = flags;
    out[2]  = (uint8_t)(pen->x & 0xFFu);
    out[3]  = (uint8_t)((pen->x >> 8) & 0xFFu);
    out[4]  = (uint8_t)(pen->y & 0xFFu);
    out[5]  = (uint8_t)((pen->y >> 8) & 0xFFu);
    out[6]  = (uint8_t)(pen->pressure & 0xFFu);
    out[7]  = (uint8_t)((pen->pressure >> 8) & 0xFFu);
    out[8]  = (uint8_t)pen->tilt_x;
    out[9]  = (uint8_t)pen->tilt_y;
    out[10] = (uint8_t)(pen->distance & 0xFFu);
    out[11] = (uint8_t)((pen->distance >> 8) & 0xFFu);
}

uint32_t nvt_latch_cfg(uint32_t old_cfg)
{
    /* SM8850P (Kaanapali) GPIO_INTR_CFG low 5 bits:
     *   bit4 RAW_STATUS_EN = 1 (0x10)
     *   bits3:2 DETECTION  = 01 rising edge (0x04)
     *   bit1 POLARITY      = 1 high (0x02)
     *   bit0 INTR_ENABLE   = 0 (NEVER forward to TLMM summary GIC INTID 240)
     * Preserves bits [31:5] including WAKEUP_ENABLE(7) and TARGET_PROC(10:8). */
    return (old_cfg & ~0x1Fu) | 0x16u;
}

int nvt_due(uint32_t sts, uint64_t now_us, uint64_t confirm_us, uint64_t fallback_us)
{
    if (sts == UINT32_MAX) {
        return NVT_BAD;
    }
    if ((sts & 1u) != 0u) {
        return NVT_EDGE;
    }
    if (confirm_us != 0u && now_us >= confirm_us) {
        return NVT_CONFIRM;
    }
    return (now_us >= fallback_us) ? NVT_FALLBACK : NVT_WAIT;
}

int nvt_read_due(struct baldur_nvt_dev *dev, struct baldur_touch_frame *out,
                 int why, void (*ack)(void *, uint32_t))
{
    if (!dev || !out) {
        return -22;
    }
    if (why == NVT_EDGE) {
        if (!ack) {
            return -22;
        }
        /* ACK TLMM latch BEFORE SPI read so edges arriving mid-SPI are preserved. */
        ack(dev->ops.ctx, 0u);
    } else if (why != NVT_CONFIRM && why != NVT_FALLBACK) {
        return -22;
    }
    return baldur_nvt_read_frame(dev, out);
}

bool nvt_defer_lift(bool was_live, unsigned count, uint64_t now_us, uint64_t *due_us)
{
    if (!due_us) {
        return false;
    }
    if (was_live && count == 0u) {
        if (*due_us == 0u) {
            *due_us = now_us + 2000u;
        }
        if (now_us < *due_us) {
            return true;
        }
    }
    *due_us = 0u;
    return false;
}

bool nvt_prepare_direct(const struct baldur_touch_frame *in,
                        const struct baldur_touch_frame *prev,
                        struct baldur_touch_frame *next,
                        struct baldur_touch_frame *packet)
{
    if (!in || !prev || !next || !packet) {
        return false;
    }
    unsigned live = 0u;
    memset(next, 0, sizeof(*next));

    for (unsigned i = 0u; i < in->count && i < BALDUR_TOUCH_MAX_FINGERS; ++i) {
        struct baldur_touch_contact c = in->contacts[i];
        if (!c.active || c.id >= BALDUR_TOUCH_MAX_FINGERS) {
            continue;
        }
        ++c.id; /* HID contact ID 1..10; 0 is reserved for unused padding. */
        if ((live & (1u << c.id)) != 0u) {
            continue;
        }
        live |= (1u << c.id);
        next->contacts[next->count++] = c;
    }

    *packet = *next;
    bool same = (next->count != 0u && next->count == prev->count);

    for (unsigned i = 0u; i < prev->count && i < BALDUR_TOUCH_MAX_FINGERS; ++i) {
        struct baldur_touch_contact c = prev->contacts[i];
        if (c.id == 0u || c.id > BALDUR_TOUCH_MAX_FINGERS) {
            continue;
        }
        if ((live & (1u << c.id)) == 0u) {
            if (packet->count < BALDUR_TOUCH_MAX_FINGERS) {
                c.active = 0u;
                packet->contacts[packet->count++] = c;
            }
            same = false;
        } else {
            for (unsigned j = 0u; j < next->count; ++j) {
                const struct baldur_touch_contact *d = &next->contacts[j];
                if (d->id == c.id && (d->x != c.x || d->y != c.y)) {
                    same = false;
                }
            }
        }
    }
    return same;
}

void nvt_rate_push(struct nvt_rate *r, uint64_t us)
{
    if (!r) {
        return;
    }
    if (r->n != 0u && us <= r->t[(r->head + 63u) & 63u]) {
        r->n = 0u;
    }
    r->t[r->head] = us;
    r->head = (r->head + 1u) & 63u;
    if (r->n < 64u) {
        ++r->n;
    }
}

uint32_t nvt_rate_get(const struct nvt_rate *r, uint64_t now_us,
                      uint64_t *avg_us, uint64_t *maxdt_us)
{
    uint64_t local_max = 0u;
    if (avg_us) {
        *avg_us = 0u;
    }
    if (maxdt_us) {
        *maxdt_us = 0u;
    }
    if (!r || r->n < 2u) {
        return 0u;
    }

    unsigned a = (r->head + 64u - r->n) & 63u;
    unsigned k = r->n - 1u;
    uint64_t last = r->t[(a + k) & 63u];
    uint64_t elapsed = last - r->t[a];
    if (elapsed == 0u || now_us < last || (now_us - last) >= 100000u) {
        return 0u;
    }

    for (unsigned i = 1u; i <= k; ++i) {
        uint64_t dt = r->t[(a + i) & 63u] - r->t[(a + i - 1u) & 63u];
        if (dt > local_max) {
            local_max = dt;
        }
    }
    if (avg_us) {
        *avg_us = (elapsed + k / 2u) / k;
    }
    if (maxdt_us) {
        *maxdt_us = local_max;
    }
    return (uint32_t)((1000000ULL * k + elapsed / 2u) / elapsed);
}
