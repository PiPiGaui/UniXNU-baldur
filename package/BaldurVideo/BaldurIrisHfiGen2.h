/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris HFI Gen2 Queue & Packet Codec (Phase-0 + Phase-1
 * session open/subscribe/buffer/drain/close for H.264/HEVC/VP9/AV1 decode).
 * Pure freestanding C11, host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_HFI_GEN2_H
#define BALDUR_IRIS_HFI_GEN2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mainline Iris HFI Gen2 queue geometry:
 *   - Queue table header: 456 B at offset 0
 *   - 3 queues x 1 MiB (1024 * 64 * 16 = 0x100000 B) starting right after table
 *   - Queue block size rounded to 4 KiB: 0x301000 B
 *   - SFR buffer: 4 KiB at offset 0x301000 -> total mapped RAM 0x302000 B (770 pages)
 *   - UC_REGION_SIZE reported to VPU: 1 MiB aligned = 0x400000 B (4 MiB) */
#define BALDUR_IRIS_IFACEQ_QUEUE_SIZE     (1024U * 64U * 16U) /* 0x100000 = 1 MiB */
#define BALDUR_IRIS_QTBL_BYTES            456U
#define BALDUR_IRIS_QUEUE_BYTES           0x301000U
#define BALDUR_IRIS_SFR_OFF               BALDUR_IRIS_QUEUE_BYTES
#define BALDUR_IRIS_SFR_BYTES             0x001000U
#define BALDUR_IRIS_UC_MAP_BYTES          (BALDUR_IRIS_QUEUE_BYTES + BALDUR_IRIS_SFR_BYTES) /* 0x302000 */
#define BALDUR_IRIS_UC_REGION_SIZE        0x400000U
#define BALDUR_IRIS_CORE_PKT_SIZE         4096U

/* HFI Gen2 Command IDs */
#define BALDUR_HFI_CMD_BEGIN              0x01000000U
#define BALDUR_HFI_CMD_INIT               0x01000001U
#define BALDUR_HFI_CMD_POWER_COLLAPSE     0x01000002U
#define BALDUR_HFI_CMD_OPEN               0x01000003U
#define BALDUR_HFI_CMD_CLOSE              0x01000004U
#define BALDUR_HFI_CMD_START              0x01000005U
#define BALDUR_HFI_CMD_STOP               0x01000006U
#define BALDUR_HFI_CMD_DRAIN              0x01000007U
#define BALDUR_HFI_CMD_RESUME             0x01000008U
#define BALDUR_HFI_CMD_BUFFER             0x01000009U
#define BALDUR_HFI_CMD_SUBSCRIBE_MODE     0x0100000BU
#define BALDUR_HFI_CMD_SETTINGS_CHANGE    0x0100000CU
#define BALDUR_HFI_CMD_PAUSE              0x01000011U
#define BALDUR_HFI_CMD_END                0x01FFFFFFU

/* HFI Gen2 Property IDs */
#define BALDUR_HFI_PROP_BEGIN             0x03000000U
#define BALDUR_HFI_PROP_IMAGE_VERSION     0x03000001U
#define BALDUR_HFI_PROP_INTRA_FRAME_PC    0x03000002U
#define BALDUR_HFI_PROP_UBWC_MAX_CH       0x03000003U
#define BALDUR_HFI_PROP_UBWC_MAL_LEN      0x03000004U
#define BALDUR_HFI_PROP_UBWC_HBB          0x03000005U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL1   0x03000006U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL2   0x03000007U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL3   0x03000008U
#define BALDUR_HFI_PROP_UBWC_BANK_SPREAD  0x03000009U
#define BALDUR_HFI_PROP_DEBUG_CONFIG      0x0300000AU
#define BALDUR_HFI_PROP_DEBUG_LOG_LEVEL   0x0300000BU
#define BALDUR_HFI_PROP_CODEC             0x03000100U
#define BALDUR_HFI_PROP_COLOR_FORMAT      0x03000101U
#define BALDUR_HFI_PROP_BITSTREAM_RES     0x03000103U
#define BALDUR_HFI_PROP_LINEAR_STRIDE     0x03000104U
#define BALDUR_HFI_PROP_CROP_OFFSETS      0x03000105U
#define BALDUR_HFI_PROP_PROFILE           0x03000107U
#define BALDUR_HFI_PROP_LEVEL             0x03000108U
#define BALDUR_HFI_PROP_TIER              0x03000109U
#define BALDUR_HFI_PROP_STAGE             0x0300010AU
#define BALDUR_HFI_PROP_PIPE              0x0300010BU
#define BALDUR_HFI_PROP_BIT_DEPTH         0x0300010FU
#define BALDUR_HFI_PROP_CODED_FRAMES      0x03000120U
#define BALDUR_HFI_PROP_CABAC_SESSION     0x03000121U
#define BALDUR_HFI_PROP_BUF_HOST_MAX_CNT  0x03000123U
#define BALDUR_HFI_PROP_BUF_FW_MIN_OUT    0x03000124U
#define BALDUR_HFI_PROP_PIC_ORDER_CNT     0x03000128U
#define BALDUR_HFI_PROP_SIGNAL_COLOR      0x03000155U
#define BALDUR_HFI_PROP_DECODE_ORDER_OUT  0x0300015BU
#define BALDUR_HFI_PROP_PICTURE_TYPE      0x03000162U
#define BALDUR_HFI_PROP_DEC_DEFAULT_HDR   0x03000168U
#define BALDUR_HFI_PROP_DEC_RAP_START     0x03000169U
#define BALDUR_HFI_PROP_NO_OUTPUT         0x0300016AU
#define BALDUR_HFI_PROP_RAW_RESOLUTION    0x03000178U
#define BALDUR_HFI_PROP_AV1_FILM_GRAIN    0x03000180U
#define BALDUR_HFI_PROP_AV1_SUPER_BLOCK   0x03000181U
#define BALDUR_HFI_PROP_OPB_ENABLE        0x03000184U
#define BALDUR_HFI_PROP_AV1_DRAP_CONFIG   0x03000189U
#define BALDUR_HFI_PROP_COMV_BUF_COUNT    0x03000193U
#define BALDUR_HFI_PROP_END               0x03FFFFFFU

/* HFI Gen2 Session / System Error & Info IDs */
#define BALDUR_HFI_SESS_ERR_BEGIN         0x04000000U
#define BALDUR_HFI_SESS_ERR_END           0x04FFFFFFU
#define BALDUR_HFI_SYS_ERR_BEGIN          0x05000000U
#define BALDUR_HFI_SYS_ERROR_WD_TIMEOUT   0x05000001U
#define BALDUR_HFI_SYS_ERR_END            0x05FFFFFFU
#define BALDUR_HFI_INFO_BEGIN             0x06000000U
#define BALDUR_HFI_INFO_DATA_CORRUPT      0x06000002U
#define BALDUR_HFI_INFO_BUFFER_OVERFLOW   0x06000004U
#define BALDUR_HFI_INFO_DRAIN_LAST        0x06000006U
#define BALDUR_HFI_INFO_PSC_LAST          0x06000007U
#define BALDUR_HFI_INFO_END               0x06FFFFFFU

/* Picture type bits */
#define BALDUR_HFI_PICTURE_NOSHOW         0x00000040U

/* Subscribe Modes */
#define BALDUR_HFI_MODE_PSC               0x00000001U
#define BALDUR_HFI_MODE_PROPERTY          0x00000002U

/* Color formats & Codec types */
#define BALDUR_HFI_COLOR_FMT_NV12         1U
#define BALDUR_HFI_COLOR_FMT_P010         3U
#define BALDUR_HFI_CODEC_DEC_AVC          1U
#define BALDUR_HFI_CODEC_DEC_HEVC         3U
#define BALDUR_HFI_CODEC_DEC_VP9          5U
#define BALDUR_HFI_CODEC_DEC_AV1          7U

/* Buffer types */
#define BALDUR_HFI_BUF_BITSTREAM          1U
#define BALDUR_HFI_BUF_RAW                2U
#define BALDUR_HFI_BUF_PARTIAL_DATA       5U
#define BALDUR_HFI_BUF_DPB                6U
#define BALDUR_HFI_BUF_BIN                7U
#define BALDUR_HFI_BUF_LINE               8U
#define BALDUR_HFI_BUF_ARP                9U
#define BALDUR_HFI_BUF_COMV               10U
#define BALDUR_HFI_BUF_NON_COMV           11U
#define BALDUR_HFI_BUF_PERSIST            12U

/* Buffer host/firmware flags */
#define BALDUR_HFI_BUF_HOST_FLAG_RELEASE      0x00000001U
#define BALDUR_HFI_BUF_HOST_FLAG_READONLY     0x00000010U
#define BALDUR_HFI_BUF_HOST_FLAG_CODEC_CFG    0x00000100U
#define BALDUR_HFI_BUF_HOST_FLAG_NON_SECURE   0x00000200U

#define BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE   0x00000001U
#define BALDUR_HFI_BUF_FW_FLAG_READONLY       0x00000010U
#define BALDUR_HFI_BUF_FW_FLAG_LAST           0x10000000U
#define BALDUR_HFI_BUF_FW_FLAG_PSC_LAST       0x20000000U

/* Packet host/firmware flags */
#define BALDUR_HFI_HOST_FLAGS_NONE        0x00000000U
#define BALDUR_HFI_HOST_FLAGS_INTR_REQ    0x00000001U
#define BALDUR_HFI_HOST_FLAGS_RESP_REQ    0x00000002U
#define BALDUR_HFI_HOST_FLAGS_NON_DISCARD 0x00000004U
#define BALDUR_HFI_HOST_FLAGS_GET_PROP    0x00000008U

#define BALDUR_HFI_FW_FLAGS_SUCCESS       0x00000001U
#define BALDUR_HFI_FW_FLAGS_INFO          0x00000002U
#define BALDUR_HFI_FW_FLAGS_SESSION_ERR   0x00000004U
#define BALDUR_HFI_FW_FLAGS_SYSTEM_ERR    0x00000008U

/* Payload info types */
#define BALDUR_HFI_PAYLOAD_NONE           0U
#define BALDUR_HFI_PAYLOAD_U32            1U
#define BALDUR_HFI_PAYLOAD_S32            2U
#define BALDUR_HFI_PAYLOAD_U64            3U
#define BALDUR_HFI_PAYLOAD_S64            4U
#define BALDUR_HFI_PAYLOAD_STRUCTURE      5U
#define BALDUR_HFI_PAYLOAD_BLOB           6U
#define BALDUR_HFI_PAYLOAD_STRING         7U
#define BALDUR_HFI_PAYLOAD_Q16            8U
#define BALDUR_HFI_PAYLOAD_U32_ENUM       9U
#define BALDUR_HFI_PAYLOAD_32_PACKED      10U
#define BALDUR_HFI_PAYLOAD_U32_ARRAY      11U
#define BALDUR_HFI_PAYLOAD_S32_ARRAY      12U
#define BALDUR_HFI_PAYLOAD_64_PACKED      13U

#define BALDUR_HFI_PORT_NONE              0U
#define BALDUR_HFI_PORT_BITSTREAM         1U
#define BALDUR_HFI_PORT_RAW               2U
#define BALDUR_HFI_VIDEO_ARCH_LX          1U

/* Exact 64-byte HFI Gen2 buffer wire descriptor (verified against VPU 4.0 HFI). */
struct baldur_iris_hfi_buffer {
	uint32_t type;
	uint32_t index;
	uint64_t base_address;
	uint32_t addr_offset;
	uint32_t buffer_size;
	uint32_t data_offset;
	uint32_t data_size;
	uint64_t timestamp;
	uint32_t flags;
	uint32_t reserved[5];
};

/* Message-scoped frame metadata pre-scanned across all packets of one HFI message. */
struct baldur_hfi_frame_info {
	uint32_t picture;
	bool     no_output;
	bool     corrupt;
	bool     overflow;
};

typedef void (*baldur_iris_hfi_session_cb_t)(void *ctx,
                                             uint32_t session_id,
                                             uint32_t type,
                                             uint32_t flags,
                                             uint32_t port,
                                             uint32_t payload_info,
                                             const uint8_t *payload,
                                             uint32_t payload_bytes,
                                             const struct baldur_hfi_frame_info *info);

typedef void (*baldur_iris_hfi_dbg_cb_t)(void *ctx, uint32_t level, const char *msg);

struct baldur_iris_hfi_state {
	volatile uint8_t            *uc_va;
	uint32_t                     uc_iova;
	uint32_t                     header_id;
	uint32_t                     packet_id;
	bool                         init_done;
	bool                         init_failed;
	bool                         sys_error;
	uint32_t                     last_error;
	uint32_t                     msg_packets;
	uint32_t                     dbg_packets;
	char                         fw_version[128];
	char                         sfr_msg[128];
	char                         dbg_msg[128];
	char                         dbg_err_msg[128];
	baldur_iris_hfi_session_cb_t session_cb;
	void                        *session_cb_ctx;
	baldur_iris_hfi_dbg_cb_t     dbg_cb;
	void                        *dbg_cb_ctx;
};

bool     baldur_iris_hfi_init_region(struct baldur_iris_hfi_state *st,
                                     volatile uint8_t *uc_va, uint32_t uc_size,
                                     uint32_t uc_iova);
void     baldur_iris_hfi_set_session_cb(struct baldur_iris_hfi_state *st,
                                        baldur_iris_hfi_session_cb_t cb,
                                        void *ctx);
void     baldur_iris_hfi_set_dbg_cb(struct baldur_iris_hfi_state *st,
                                    baldur_iris_hfi_dbg_cb_t cb,
                                    void *ctx);
bool     baldur_iris_hfi_enqueue_sys_init(struct baldur_iris_hfi_state *st, uint32_t ubwc_hbb);
bool     baldur_iris_hfi_enqueue_get_version(struct baldur_iris_hfi_state *st);
bool     baldur_iris_hfi_enqueue_ifpc(struct baldur_iris_hfi_state *st, uint32_t enable);
bool     baldur_iris_hfi_enqueue_debug_config(struct baldur_iris_hfi_state *st, uint32_t level_mask);
bool     baldur_iris_hfi_enqueue_session_pkt(struct baldur_iris_hfi_state *st,
                                             uint32_t hdr_session_id,
                                             uint32_t type,
                                             uint32_t flags,
                                             uint32_t payload_info,
                                             uint32_t port,
                                             const void *payload,
                                             uint32_t payload_bytes);
bool     baldur_iris_hfi_enqueue_session_open(struct baldur_iris_hfi_state *st,
                                              uint32_t session_id,
                                              uint32_t codec_type);
bool     baldur_iris_hfi_enqueue_session_prop_u32(struct baldur_iris_hfi_state *st,
                                                  uint32_t session_id,
                                                  uint32_t port,
                                                  uint32_t prop_id,
                                                  uint32_t payload_info,
                                                  uint32_t value);
bool     baldur_iris_hfi_enqueue_session_prop_u64_pair(struct baldur_iris_hfi_state *st,
                                                       uint32_t session_id,
                                                       uint32_t port,
                                                       uint32_t prop_id,
                                                       uint32_t payload_info,
                                                       uint32_t lo,
                                                       uint32_t hi);
bool     baldur_iris_hfi_enqueue_subscribe_mode(struct baldur_iris_hfi_state *st,
                                                uint32_t session_id,
                                                uint32_t port,
                                                uint32_t mode,
                                                const uint32_t *props,
                                                uint32_t count);
bool     baldur_iris_hfi_enqueue_session_cmd(struct baldur_iris_hfi_state *st,
                                             uint32_t session_id,
                                             uint32_t port,
                                             uint32_t cmd_id);
bool     baldur_iris_hfi_enqueue_session_resume(struct baldur_iris_hfi_state *st,
                                                uint32_t session_id,
                                                uint32_t port,
                                                uint32_t resume_type);
bool     baldur_iris_hfi_enqueue_buffer(struct baldur_iris_hfi_state *st,
                                        uint32_t session_id,
                                        uint32_t port,
                                        const struct baldur_iris_hfi_buffer *buf,
                                        bool release);
uint32_t baldur_iris_hfi_drain_msgq(struct baldur_iris_hfi_state *st);
uint32_t baldur_iris_hfi_drain_dbgq(struct baldur_iris_hfi_state *st);
void     baldur_iris_hfi_read_sfr(struct baldur_iris_hfi_state *st);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_HFI_GEN2_H */
