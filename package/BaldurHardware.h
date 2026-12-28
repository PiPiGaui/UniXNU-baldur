/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Authoritative Hardware Address, IRQ, GPIO, Power Rail & Timing Table.
 *
 * Cross-verified against:
 *   - torvalds/linux arch/arm64/boot/dts/qcom/kaanapali.dtsi
 *   - joonhoekim/tb323fu-linux kernel/dts/baldur-*.dtsi & patches 0020..0252
 *   - Live TB323FU_PRC ZUXOS 2.0.12.043 ADB/DT evidence (slot _b, 16 GiB RAM, 512 GB UFS)
 *   - SM8850P sibling bring-ups (UniXNU-wuji / UniXNU-pudding)
 *
 * Pure freestanding C11 header; zero proprietary binaries or legacy SoC constants.
 */
#ifndef BALDUR_HARDWARE_H
#define BALDUR_HARDWARE_H

#include <stdint.h>

/* =========================================================================
 * 1. Core SoC Infrastructure (SM8850P / Kaanapali)
 * ========================================================================= */
#define BALDUR_GCC_PA                    0x00100000ULL
#define BALDUR_GCC_SIZE                  0x001F4200ULL

#define BALDUR_TLMM_PA                   0x0F100000ULL
#define BALDUR_TLMM_SIZE                 0x00300000ULL
#define BALDUR_TLMM_PIN_STRIDE           0x00001000ULL
#define BALDUR_TLMM_SUMMARY_SPI          208U  /* INTID 240; shared level-high, never unmask globally */

#define BALDUR_APPS_SMMU_PA              0x15000000ULL
#define BALDUR_APPS_SMMU_SIZE            0x00200000ULL /* 81 context banks */

#define BALDUR_GICD_PA                   0x17000000ULL
#define BALDUR_GICR_PA                   0x17080000ULL
#define BALDUR_GICR_STRIDE               0x00040000ULL

#define BALDUR_APPS_RSC_DRV2_PA          0x18920000ULL
#define BALDUR_APPS_RSC_DRV2_SIZE        0x00010000ULL
#define BALDUR_APPS_RSC_TCS_OFF          0x0D00U

#define BALDUR_SPMI_CORE_PA              0x0C400000ULL
#define BALDUR_SPMI_CHNL_MAP_PA          0x0C403000ULL
#define BALDUR_SPMI_OWNER0_PA            0x0C42A000ULL
#define BALDUR_SPMI_OWNER1_PA            0x0C43B000ULL
#define BALDUR_SPMI_OBSRVR_PA            0x0C4C0000ULL
#define BALDUR_SPMI_CHNLS_PA             0x0C900000ULL

/* =========================================================================
 * 2. Reserved Memory Regions (verified on live TB323FU ZUXOS 2.0.12.043)
 * ========================================================================= */
#define BALDUR_CMD_DB_PA                 0x81C60000ULL
#define BALDUR_CMD_DB_SIZE               0x00020000ULL
#define BALDUR_SMEM_PA                   0x81D00000ULL
#define BALDUR_SMEM_SIZE                 0x00200000ULL

#define BALDUR_GPU_ZAP_PA                0x9959A000ULL
#define BALDUR_GPU_ZAP_SIZE              0x00002000ULL

#define BALDUR_CAMERA_MEM_PA             0x99600000ULL
#define BALDUR_CAMERA2_MEM_PA            0x99E00000ULL
#define BALDUR_VIDEO_MEM_PA              0x9A600000ULL

#define BALDUR_SOCCP_PA                  0xA03D0000ULL
#define BALDUR_SOCCP_DTB_PA              0xA08D0000ULL

#define BALDUR_ADSP_DTB_PA               0xA1380000ULL
#define BALDUR_ADSP_DTB_SIZE             0x00080000ULL /* 512 KiB */
#define BALDUR_ADSP_SLPI_PA              0xA1400000ULL
#define BALDUR_ADSP_SLPI_SIZE            0x04600000ULL /* 70.00 MiB exact */

#define BALDUR_SPLASH_FB_PA              0xFC800000ULL
#define BALDUR_SPLASH_FB_SIZE            0x02B00000ULL

/* Low-4 GiB dedicated DMA pools kept outside XNU VM (aligned 64 KiB) */
#define BALDUR_WIFI_DMA_PA               0xB0000000ULL
#define BALDUR_WIFI_DMA_SIZE             (128U * 1024U * 1024U)
#define BALDUR_AUDIO_DMA_PA              0xD0000000ULL
#define BALDUR_AUDIO_DMA_SIZE            0x00040000ULL

/* =========================================================================
 * 3. Display (SM8850 DPU v13.0, Dual-DSI CSOT NT36523 1904x3040, AW99706)
 * ========================================================================= */
#define BALDUR_MDSS_PA                   0x09800000ULL
#define BALDUR_MDSS_SIZE                 0x001C8800ULL
#define BALDUR_MDP_OFF                   0x00001000U
#define BALDUR_MDSS_SPI                  83U   /* GIC INTID 115 */
#define BALDUR_DPU_SMMU_SID              0x0800U

#define BALDUR_DSI0_PA                   0x09AC0000ULL
#define BALDUR_DSI1_PA                   0x09AC3000ULL
#define BALDUR_DSI_SIZE                  0x00001000ULL
#define BALDUR_DSI_6G_REG_SHIFT          0x0004U
#define BALDUR_DSI_REG_TOTAL             0x002CU /* dsi.xml 0x28 + shift 4; V_TOTAL=[31:16], H_TOTAL=[15:0] */
#define BALDUR_DISPCC_PA                 0x09BA2000ULL
#define BALDUR_DISPCC_SIZE               0x00020000ULL

/* Panel geometry: CSOT NT36523 Dual-DSI Video Burst + DSC 1.2 (10 bpc, 2x476x20 slices/link) */
#define BALDUR_PANEL_WIDTH               1904U
#define BALDUR_PANEL_HEIGHT              3040U
#define BALDUR_PANEL_STRIDE              7616U
#define BALDUR_PANEL_LINK_WIDTH          952U
#define BALDUR_PANEL_TE_GPIO             86U   /* TLMM GPIO 86 */
/* Panel reset: pmh0110 SID 5 (F) gpio10 (active low) */
#define BALDUR_PANEL_RST_PMIC_SID        5U
#define BALDUR_PANEL_RST_PMIC_GPIO       10U

/*
 * Verified CSOT NT36523 video-mode dfps_custom timings (per 952-px link, fixed
 * DSI PHY clock 1,300,490,000 Hz across all 6 modes from stock TB323FU dtbo_a.img;
 * DSC v1.2 10 bpc -> 8 bpp, 2x476x20 slices/link -> W=254 timing clocks, D=159 widebus):
 *   - 120 Hz (ABL default): HFP=90,  HS=16, HBP=64  (H=424), VFP=26,    VS=4, VBP=330 (V=3400)
 *   - 165 Hz (stock dfps):  HFP=50,  HS=16, HBP=16  (H=336), VFP=26,    VS=4, VBP=50  (V=3120)
 *   - 144 Hz (stock dfps):  HFP=50,  HS=16, HBP=16  (H=336), VFP=481,   VS=4, VBP=50  (V=3575)
 *   -  90 Hz (stock dfps):  HFP=218, HS=16, HBP=128 (H=616), VFP=26,    VS=4, VBP=50  (V=3120)
 *   -  60 Hz (stock dfps):  HFP=90,  HS=16, HBP=64  (H=424), VFP=3426,  VS=4, VBP=330 (V=6800)
 *   -  30 Hz (stock dfps):  HFP=90,  HS=16, HBP=64  (H=424), VFP=10226, VS=4, VBP=330 (V=13600)
 */
#define BALDUR_PANEL_VTOTAL_165HZ        3120U
#define BALDUR_PANEL_VTOTAL_164HZ        3120U
#define BALDUR_PANEL_VTOTAL_144HZ        3575U
#define BALDUR_PANEL_VTOTAL_120HZ        3400U
#define BALDUR_PANEL_VTOTAL_90HZ         3120U
#define BALDUR_PANEL_VTOTAL_60HZ         6800U
#define BALDUR_PANEL_VTOTAL_30HZ         13600U

/* Backlight: Awinic AW99706A on QUP2 SE4 (I2C12 @ 0x00890000), addr 0x76, HWEN pmh0110_f gpio9 */
#define BALDUR_I2C12_PA                  0x00890000ULL
#define BALDUR_I2C12_SIZE                0x00004000ULL
#define BALDUR_I2C12_SPI                 357U
#define BALDUR_I2C12_GPIO_SDA            208U  /* qup2_se4 (eGPIO >= 204!) */
#define BALDUR_I2C12_GPIO_SCL            209U
#define BALDUR_AW99706_I2C_ADDR          0x76U
#define BALDUR_AW99706_MAX_BRIGHTNESS    4095U
#define BALDUR_AW99706_DEFAULT_BRIGHT    2047U
#define BALDUR_AW99706_REG_CFG0          0x00U /* 0x65: DC dim mode 1 */
#define BALDUR_AW99706_REG_CFG1          0x01U /* 0x39: 750 kHz, 3 A */
#define BALDUR_AW99706_REG_CFG2          0x02U /* 0x2E: 28 mA HBM, UVLO 2.2 V */
#define BALDUR_AW99706_REG_BRT_MSB       0x04U /* CFG4 bits[3:0] = brightness[11:8] */
#define BALDUR_AW99706_REG_BRT_LSB       0x05U /* CFG5 bits[7:0] = brightness[7:0] */
#define BALDUR_AW99706_REG_CFG6          0x06U /* 0x99: ramp 2 */
#define BALDUR_AW99706_REG_CFG7          0x07U /* 0x05 */
#define BALDUR_AW99706_REG_CFG12         0x0CU /* 0x48 */
#define BALDUR_AW99706_REG_CFG13         0x0DU /* 0xF8 (enable) / 0x00 (off) */

/* =========================================================================
 * 4. GPU (Adreno 840v2 / gen80200, 3-slice Gen8.2.1, UBWC 6.0)
 * ========================================================================= */
#define BALDUR_GPU_PA                    0x03D00000ULL
#define BALDUR_GPU_GMU_PA                0x03D37000ULL
#define BALDUR_GPU_CC_PA                 0x03D90000ULL
#define BALDUR_GPU_SMMU_PA               0x03DA0000ULL
#define BALDUR_GPU_CHIP_ID               0x44050A31U
#define BALDUR_GPU_GMU_CHIP_ID           0x08020100U

/* =========================================================================
 * 5. Touch & Pen (Novatek NT36536 TDDI on QUP4 SE0 / SPI19 @ 19.2 MHz)
 * ========================================================================= */
#define BALDUR_SPI19_PA                  0x01A80000ULL
#define BALDUR_SPI19_SIZE                0x00004000ULL
#define BALDUR_SPI19_SPI                 856U  /* GIC INTID 888 */
#define BALDUR_SPI19_GPIO_MISO           48U   /* qup4_se0 */
#define BALDUR_SPI19_GPIO_MOSI           49U
#define BALDUR_SPI19_GPIO_CLK            50U
#define BALDUR_SPI19_GPIO_CS             51U
#define BALDUR_TOUCH_GPIO_INT            158U  /* TLMM GPIO 158 active-high */
#define BALDUR_TOUCH_GPIO_RST            66U   /* TLMM GPIO 66 pull-up */
#define BALDUR_TOUCH_MAX_X               19040U /* 0.1 px subpixel */
#define BALDUR_TOUCH_MAX_Y               30400U /* 0.1 px subpixel */
#define BALDUR_TOUCH_PEN_MAX_PRESSURE    4095U
#define BALDUR_TOUCH_SPI_HZ              19200000U
#define BALDUR_VOL_UP_GPIO               101U  /* TLMM GPIO 101 */
#define BALDUR_LID_HALL_GPIO             65U   /* TLMM GPIO 65 active-low (ROHM BU52053NVX on L1B_E0) */
#define BALDUR_SPMI_PON_PPID             0x013U /* PMK8850 SID 0, PID 0x13 (RT_STS 0x10 bit7=PWR, bit6=RESIN) */

/* =========================================================================
 * 6. Audio (SM8850 ADSP AudioReach + Dual Awinic AW882xx PID 0x2308 + WCD9395)
 * ========================================================================= */
#define BALDUR_ADSP_PAS_PA               0x06800000ULL
#define BALDUR_I2C4_PA                   0x00A90000ULL /* QUP1 SE4 */
#define BALDUR_I2C4_SIZE                 0x00004000ULL
#define BALDUR_I2C4_SPI                  832U
#define BALDUR_I2C4_GPIO_SDA             36U   /* qup1_se4 */
#define BALDUR_I2C4_GPIO_SCL             37U
#define BALDUR_AW882XX_CHIP_ID           0x2308U
#define BALDUR_AW882XX_ADDR_LEFT         0x34U /* channel 0 */
#define BALDUR_AW882XX_ADDR_RIGHT        0x37U /* channel 1 */
#define BALDUR_AW882XX_GPIO_RST_LEFT     114U  /* TLMM GPIO 114 */
#define BALDUR_AW882XX_GPIO_RST_RIGHT    71U   /* TLMM GPIO 71 (TB323FU!) */
#define BALDUR_MI2S_GPIO_SCK             122U  /* i2s0_sck */
#define BALDUR_MI2S_GPIO_D0              123U  /* i2s0_data0 (TX) */
#define BALDUR_MI2S_GPIO_D1              124U  /* i2s0_data1 (RX speakers) */
#define BALDUR_MI2S_GPIO_WS              125U  /* i2s0_ws */
#define BALDUR_AUDIO_WCD_RST_GPIO        161U  /* WCD9395 mic codec reset (active-low) */

/* =========================================================================
 * 7. Dual Type-C USB (DWC3 + UCSI Dual Port + GPIO30 Mux + Dual FSA4480) & DP0
 * ========================================================================= */
#define BALDUR_USB_DWC3_PA               0x0A600000ULL
#define BALDUR_USB_DWC3_SIZE             0x0000E000ULL
#define BALDUR_USB_QSCRATCH_PA           0x0A6F8800ULL
#define BALDUR_USB_GCC_PAGE_OFF          0x00139000U
#define BALDUR_USB_SPI                   133U
#define BALDUR_USB_SMMU_SID              0x0040U
#define BALDUR_USB_HSPHY_PA              0x088E3000ULL /* M31 eUSB2 PHY */
#define BALDUR_USB_DP_QMPPHY_PA          0x088E8000ULL /* QMP USB3-DP Combo PHY */
#define BALDUR_USB_DP_QMPPHY_SIZE        0x00004000ULL

/* Dual Type-C HS port mux: TLMM GPIO 30 (LOW = bottom USB 3.2+DP, HIGH = side USB 2.0) */
#define BALDUR_USB_HS_PORT_SEL_GPIO      30U
/* Dual FSA4480 SBU/audio switches on QUP1 SE5 (I2C5 @ 0x00A94000) */
#define BALDUR_I2C5_PA                   0x00A94000ULL
#define BALDUR_I2C5_SIZE                 0x00004000ULL
#define BALDUR_I2C5_SPI                  833U
#define BALDUR_I2C5_GPIO_SDA             52U   /* qup1_se5 */
#define BALDUR_I2C5_GPIO_SCL             53U
#define BALDUR_FSA4480_ADDR_BOTTOM       0x43U /* port0: bottom USB 3.2 + DP */
#define BALDUR_FSA4480_ADDR_SIDE         0x42U /* port1: side USB 2.0 */

/* DisplayPort Alt-Mode controller 0 on bottom USB-C (DPU INTF_0, MDSS IRQ 12) */
#define BALDUR_DP0_AHB_PA                0x09AD2000ULL
#define BALDUR_DP0_AHB_SIZE              0x0000010CU
#define BALDUR_DP0_AUX_PA                0x09AD2200ULL
#define BALDUR_DP0_AUX_SIZE              0x000000C8ULL
#define BALDUR_DP0_LINK_PA               0x09AD3000ULL
#define BALDUR_DP0_LINK_SIZE             0x00000B78ULL
#define BALDUR_DP0_P0_PA                 0x09AD4000ULL
#define BALDUR_DP0_P1_PA                 0x09AD5000ULL
#define BALDUR_DP0_MDSS_IRQ              12U

/* =========================================================================
 * 8. Wireless: Qualcomm WCN7860 Peach v2 Wi-Fi 7 (PCIe0) & Bluetooth 6.0 (QUP3 SE5)
 * ========================================================================= */
#define BALDUR_PCIE0_PARF_PA             0x01C00000ULL
#define BALDUR_PCIE0_MHI_PA              0x01C03000ULL
#define BALDUR_PCIE0_DBI_PA              0x40000000ULL
#define BALDUR_PCIE0_CFG_PA              0x40100000ULL
#define BALDUR_PCIE0_MEM32_PA            0x40400000ULL
#define BALDUR_PCIE0_SMMU_SID_BASE       0x1400U
#define BALDUR_PCIE0_SMMU_SID_MASK       0x0001U /* 0x1400 RC + 0x1401 WCN7860 EP */
#define BALDUR_WCN7860_PCI_ID            0x110E17CBU

#define BALDUR_GPIO_WLAN_EN              16U
#define BALDUR_GPIO_WCN_SW_CTRL          18U
#define BALDUR_GPIO_WCN_SW_CX            19U
#define BALDUR_GPIO_PCIE0_PERST          102U
#define BALDUR_GPIO_PCIE0_CLKREQ         103U
#define BALDUR_GPIO_PCIE0_WAKE           104U
#define BALDUR_GPIO_WLAN_HOST_SOL        204U  /* eGPIO */
#define BALDUR_GPIO_WLAN_DEV_SOL         205U  /* eGPIO */
#define BALDUR_SPMI_SLEEP_CLK_PPID       0x0BAU /* pmk8850@0 gpio3 */
#define BALDUR_SPMI_BT_EN_PPID           0x98CU /* pmh0104@9 gpio5 */

/* Bluetooth HSUART: QUP3 SE5 (0x01994000), Wrapper 0x019C0000, SPI 587, SID 0x04C3 */
#define BALDUR_BT_QUP3_WRAP_PA           0x019C0000ULL
#define BALDUR_BT_UART_PA                0x01994000ULL
#define BALDUR_BT_UART_SPI               587U  /* GIC INTID 619 */
#define BALDUR_BT_QUP3_SMMU_SID          0x04C3U
#define BALDUR_BT_GPIO_CTS               24U
#define BALDUR_BT_GPIO_RFR               25U
#define BALDUR_BT_GPIO_TX                26U
#define BALDUR_BT_GPIO_RX                27U

/* =========================================================================
 * 9. Cameras: SM8850 Kaanapali CAMSS (Rear Samsung S5KJNS + Front GalaxyCore GC08A8)
 * ========================================================================= */
#define BALDUR_CAMSS_TOP_PA              0x0900B000ULL
#define BALDUR_CAMSS_CSID_LITE0_PA       0x092D3000ULL
#define BALDUR_CAMSS_CSID_LITE1_PA       0x092E7000ULL
#define BALDUR_CAMSS_VFE_LITE0_PA        0x092DC000ULL
#define BALDUR_CAMSS_VFE_LITE1_PA        0x092F0000ULL
#define BALDUR_CAMSS_CCI0_PA             0x0941B000ULL /* Rear S5KJNS (M0 @ 0x56), SPI 426 */
#define BALDUR_CAMSS_CCI0_SIZE           0x00001000ULL
#define BALDUR_CAMSS_CCI0_SPI            426U
#define BALDUR_CAMSS_CCI2_PA             0x0941D000ULL /* Front GC08A8 (M1 @ 0x31), SPI 428 */
#define BALDUR_CAMSS_CCI2_SIZE           0x00001000ULL
#define BALDUR_CAMSS_CCI2_SPI            428U
#define BALDUR_CAM_REAR_CCI_SDA_GPIO     109U  /* TLMM func1 = cci_i2c_sda0 (CCI0 M0) */
#define BALDUR_CAM_REAR_CCI_SCL_GPIO     110U  /* TLMM func1 = cci_i2c_scl0 (CCI0 M0) */
#define BALDUR_CAM_FRONT_CCI_SDA_GPIO    115U  /* TLMM GPIO 115 func1 = cci_i2c_sda5 (CCI2 M1) */
#define BALDUR_CAM_FRONT_CCI_SCL_GPIO    116U  /* TLMM GPIO 116 func1 = cci_i2c_scl5 (CCI2 M1) */
#define BALDUR_TLMM_I2C_STRONG_PULL      (1U << 13) /* BIT(13) strong I2C pull-up -> 0x2007 */
#define BALDUR_CAM_MCLK_CLK_NAME         "C11A_E0"  /* RPMH_DIV_CLK1 (19.2 MHz, verified from cmd-db) */
#define BALDUR_SPMI_GPIO_FUNC2           3U    /* PMIC GPIO OUT_CTL source select for func2 */
#define BALDUR_CAMSS_CSIPHY2_PA          0x09527000ULL /* Front GC08A8, SPI 479 */
#define BALDUR_CAMSS_CSIPHY2_SPI         479U
#define BALDUR_CAMSS_CSIPHY3_PA          0x09529000ULL /* Rear S5KJNS, SPI 448 */
#define BALDUR_CAMSS_CSIPHY3_SPI         448U
#define BALDUR_CAMCC_PA                  0x0956D000ULL
#define BALDUR_CAMCC_SIZE                0x00080000ULL

/* Rear: Samsung S5KJNS (50 MP, 12.5 MP binned 4072x3072@30, GRBG) + GT9764 VCM */
#define BALDUR_CAM_REAR_CCI_MASTER       0U
#define BALDUR_CAM_REAR_I2C_ADDR         0x56U /* 7-bit */
#define BALDUR_CAM_REAR_CHIP_ID_REG      0x0000U
#define BALDUR_CAM_REAR_CHIP_ID          0x38EEU
#define BALDUR_CAM_REAR_VCM_ADDR         0x0CU /* Giantec GT9764 on CCI0 M0 */
#define BALDUR_CAM_REAR_PMIC_RST_GPIO    11U   /* PMH0110_I gpio11 */
#define BALDUR_CAM_REAR_MCLK_PMK_GPIO    1U    /* PMK8850 gpio1 func2 (19.2 MHz) */

/* Front: GalaxyCore GC08A8 (8 MP, 3264x2448@30, RGGB) */
#define BALDUR_CAM_FRONT_CCI_MASTER      1U
#define BALDUR_CAM_FRONT_I2C_ADDR        0x31U /* 7-bit */
#define BALDUR_CAM_FRONT_CHIP_ID_REG     0x03F0U
#define BALDUR_CAM_FRONT_CHIP_ID         0x08A8U
#define BALDUR_CAM_FRONT_PMIC_RST_GPIO   12U   /* PMH0110_I gpio12 */
#define BALDUR_CAM_FRONT_MCLK_PMK_GPIO   8U    /* PMK8850 gpio8 func2 (19.2 MHz) */

/* =========================================================================
 * 10. Video Codec: SM8850P Kaanapali Iris VPU 4.0 (vpu40_2v.mbn, PAS ID 9)
 * ========================================================================= */
#define BALDUR_IRIS_PA                   0x02000000ULL
#define BALDUR_IRIS_SIZE                 0x000F0000ULL
#define BALDUR_VIDEOCC_PA                0x020F0000ULL
#define BALDUR_VIDEOCC_SIZE              0x00010000ULL
#define BALDUR_IRIS_SPI                  174U  /* GIC INTID 206 */
#define BALDUR_IRIS_INTID                (32U + BALDUR_IRIS_SPI)
#define BALDUR_VIDEO_MEM_SIZE            0x00800000ULL /* 8 MiB: 0x9A600000..0x9AE00000 */
#define BALDUR_IRIS_PAS_ID               9U
#define BALDUR_IRIS_SID0                 0x1940U
#define BALDUR_IRIS_SID1                 0x1943U
#define BALDUR_IRIS_SID2                 0x1944U
#define BALDUR_IRIS_SID3                 0x1A20U
#define BALDUR_IRIS_IOVA_START           0x25800000U
#define BALDUR_IRIS_IOVA_END             0xE0000000U

/* =========================================================================
 * 11. Compute DSP / NPU: SM8850P Hexagon HTP v81 (cdsp.mdt, PAS 18 & 37)
 * ========================================================================= */
#define BALDUR_IPCC_PA                   0x01106000ULL /* MPROC IPCC (SPI 246 / INTID 278) */
#define BALDUR_IPCC_SPI                  246U
#define BALDUR_IPCC_INTID                (32U + BALDUR_IPCC_SPI)
#define BALDUR_TCSR_MUTEX3_PA            0x01F43000ULL /* SMEM HW mutex #3 */
#define BALDUR_AOSS_QMP_PA               0x0C300000ULL /* AOSS QMP mailbox RAM (1 KiB) */
#define BALDUR_AOSS_QMP_SIZE             0x00004000ULL

#define BALDUR_CDSP_PA                   0x9B500000ULL /* cdsp_region (25.00 MiB, no-map) */
#define BALDUR_CDSP_SIZE                 0x01900000ULL
#define BALDUR_CDSP_DTB_PA               0x9CE00000ULL /* q6_cdsp_dtb_region (512 KiB, no-map) */
#define BALDUR_CDSP_DTB_SIZE             0x00080000ULL
#define BALDUR_CDSP_PAS_ID               18U
#define BALDUR_CDSP_DTB_PAS_ID           37U
#define BALDUR_CDSP_SMEM_PID             5U
#define BALDUR_CDSP_SMP2P_IN_ITEM        94U  /* slave-kernel (CDSP -> APPS) */
#define BALDUR_CDSP_SMP2P_OUT_ITEM       432U /* master-kernel (APPS -> CDSP) */
#define BALDUR_CDSP_CRASH_SMEM_ITEM      601U /* global SMEM crash reason */
#define BALDUR_CDSP_GLINK_DESC_ITEM      478U
#define BALDUR_CDSP_GLINK_TX_ITEM        479U
#define BALDUR_CDSP_GLINK_RX_ITEM        480U

/* Apps-SMMU compute-cb@1 (reg=1, dma-coherent, qcom,dsp-iova-format=<1> SID<<56|iova) */
#define BALDUR_CDSP_CB1_REG              1U
#define BALDUR_CDSP_SID_POS              56U
#define BALDUR_CDSP_CB1_SID0             0x19C1U
#define BALDUR_CDSP_CB1_MASK0            0x0000U
#define BALDUR_CDSP_CB1_SID1             0x1961U
#define BALDUR_CDSP_CB1_MASK1            0x0000U
#define BALDUR_CDSP_CB1_SID2             0x0C21U
#define BALDUR_CDSP_CB1_MASK2            0x0000U
#define BALDUR_CDSP_CB1_SID3             0x0C01U
#define BALDUR_CDSP_CB1_MASK3            0x0040U

#endif /* BALDUR_HARDWARE_H */
