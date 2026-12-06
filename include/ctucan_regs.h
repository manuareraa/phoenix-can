/*
 * CTU CAN FD core: register offsets and bit fields used by Phoenix CAN.
 *
 * Written from facts (offsets and bit positions) in the CTU CAN FD datasheet and the
 * behaviour of the QEMU ctucan_pci model. No code was copied.
 * Offsets are bytes from a core's base. Always access registers as 32-bit words:
 * the QEMU model treats a write to any byte of a register as a write to the whole register.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef CTUCAN_REGS_H
#define CTUCAN_REGS_H

/* ---- PCI card (QEMU ctucan_pci) ---- */
#define CTU_PCI_VID          0x1760u
#define CTU_PCI_DID          0xff00u
#define CTU_CORE_BAR         1          /* cores live in BAR1 */
#define CTU_CORE_STRIDE      0x4000u    /* core n at BAR1 + n * 0x4000 */
#define CTU_ID_MAGIC         0xCAFDu

/* ---- Core registers (32-bit words) ---- */
#define CTU_DEVICE_ID        0x00   /* [15:0] 0xCAFD, [23:16] minor, [31:24] major */
#define CTU_MODE             0x04   /* [15:0] MODE, [31:16] SETTINGS */
#define CTU_STATUS           0x08
#define CTU_COMMAND          0x0C
#define CTU_INT_STAT         0x10   /* write 1 to clear */
#define CTU_INT_ENA_SET      0x14
#define CTU_INT_ENA_CLR      0x18
#define CTU_INT_MASK_SET     0x1C
#define CTU_INT_MASK_CLR     0x20
#define CTU_BTR              0x24
#define CTU_BTR_FD           0x28
#define CTU_EWL_ERP_FS       0x2C   /* EWL [7:0], ERP [15:8], FAULT_STATE [18:16] */
#define CTU_REC_TEC          0x30   /* REC [8:0], TEC [24:16] */
#define CTU_ERR_NORM_FD      0x34   /* ERR_NORM [15:0], ERR_FD [31:16]: errors counted per bit-rate phase */
#define CTU_CTR_PRES         0x38   /* write-only, test mode only: preset REC/TEC/ERR_* */
#define CTU_FILTER_A_MASK    0x3C   /* then A_VAL 0x40, B_MASK 0x44, B_VAL 0x48, C_MASK 0x4C, C_VAL 0x50 */
#define CTU_FILTER_A_VAL     0x40
#define CTU_FILTER_CONTROL   0x5C   /* [15:0]; FILTER_STATUS in [31:16] */
#define CTU_RX_MEM_INFO      0x60   /* size words [12:0], free words [28:16] */
#define CTU_RX_POINTERS      0x64
#define CTU_RX_STATUS        0x68   /* RXE b0, RXF b1, RXFRC [14:4], RTSOP b16 */
#define CTU_RX_DATA          0x6C   /* each read pops one word */
#define CTU_TX_STATUS        0x70   /* 4 bits per TX buffer */
#define CTU_TX_COMMAND       0x74
#define CTU_TX_PRIORITY      0x78
#define CTU_RX_FR_CTR        0x84
#define CTU_TX_FR_CTR        0x88
#define CTU_TXTB(n)          (0x100u * ((n) + 1u))   /* n = 0..3 */
#define CTU_TXTB_COUNT       4

/* MODE word: MODE in [15:0] */
#define CTU_MODE_RST         (1u << 0)
#define CTU_MODE_LOM         (1u << 1)
#define CTU_MODE_STM         (1u << 2)
#define CTU_MODE_AFM         (1u << 3)
#define CTU_MODE_FDE         (1u << 4)
#define CTU_MODE_ACF         (1u << 7)
#define CTU_MODE_TSTM        (1u << 8)
/* MODE word: SETTINGS in [31:16] */
#define CTU_SET_RTRLE        (1u << 16)
#define CTU_SET_ILBP         (1u << 21)
#define CTU_SET_ENA          (1u << 22)
#define CTU_SET_NISOFD       (1u << 23)
#define CTU_SET_PEX          (1u << 24)

/* FAULT_STATE in the EWL_ERP_FS word: bit 16 error-active, 17 error-passive, 18 bus-off */
#define CTU_FS_ERA           (1u << 16)
#define CTU_FS_ERP           (1u << 17)
#define CTU_FS_BOF           (1u << 18)
/* CTR_PRES (test mode, MODE.TSTM = 1) */
#define CTU_CTRP_VAL(v)      ((v) & 0x1FFu)
#define CTU_CTRP_PTX         (1u << 9)
#define CTU_CTRP_PRX         (1u << 10)
#define CTU_CTRP_ENORM       (1u << 11)
#define CTU_CTRP_EFD         (1u << 12)

/* STATUS */
#define CTU_ST_RXNE          (1u << 0)
#define CTU_ST_DOR           (1u << 1)
#define CTU_ST_TXNF          (1u << 2)
#define CTU_ST_EFT           (1u << 3)
#define CTU_ST_RXS           (1u << 4)
#define CTU_ST_TXS           (1u << 5)
#define CTU_ST_EWL           (1u << 6)
#define CTU_ST_IDLE          (1u << 7)

/* COMMAND */
#define CTU_CMD_RRB          (1u << 2)   /* flush RX buffer */
#define CTU_CMD_CDO          (1u << 3)   /* clear data overrun */
#define CTU_CMD_ERCRST       (1u << 4)
#define CTU_CMD_RXFCRST      (1u << 5)
#define CTU_CMD_TXFCRST      (1u << 6)

/* INT_STAT / INT_ENA / INT_MASK */
#define CTU_INT_RXI          (1u << 0)
#define CTU_INT_TXI          (1u << 1)
#define CTU_INT_EWLI         (1u << 2)
#define CTU_INT_DOI          (1u << 3)
#define CTU_INT_FCSI         (1u << 4)
#define CTU_INT_ALI          (1u << 5)
#define CTU_INT_BEI          (1u << 6)
#define CTU_INT_OFI          (1u << 7)
#define CTU_INT_RXFI         (1u << 8)
#define CTU_INT_BSI          (1u << 9)
#define CTU_INT_RBNEI        (1u << 10)
#define CTU_INT_TXBHCI       (1u << 11)
#define CTU_INT_ALL          0x0FFFu

/* RX_STATUS */
#define CTU_RXS_RXE          (1u << 0)
#define CTU_RXS_RXF          (1u << 1)
#define CTU_RXS_FRC(v)       (((v) >> 4) & 0x7FFu)

/* TX_STATUS: state of buffer n in bits [4n+3:4n] */
#define CTU_TXS_STATE(v, n)  (((v) >> (4u * (n))) & 0xFu)
#define CTU_TXS_RDY          1u
#define CTU_TXS_TRAN         2u
#define CTU_TXS_ABTP         3u
#define CTU_TXS_TOK          4u
#define CTU_TXS_ERR          6u
#define CTU_TXS_ABT          7u
#define CTU_TXS_ETY          8u

/* TX_COMMAND */
#define CTU_TXC_TXCE         (1u << 0)   /* buffer -> empty */
#define CTU_TXC_TXCR         (1u << 1)   /* buffer -> ready (send) */
#define CTU_TXC_TXCA         (1u << 2)   /* abort */
#define CTU_TXC_TXB(n)       (1u << (8u + (n)))

/* Frame layout (TX buffer words and RX FIFO words) */
#define CTU_FRM_FORMAT       0x00
#define CTU_FRM_ID           0x04
#define CTU_FRM_TS_L         0x08
#define CTU_FRM_TS_U         0x0C
#define CTU_FRM_DATA         0x10
#define CTU_FF_DLC(v)        ((v) & 0xFu)
#define CTU_FF_RTR           (1u << 5)
#define CTU_FF_IDE           (1u << 6)
#define CTU_FF_FDF           (1u << 7)
#define CTU_FF_BRS           (1u << 9)
#define CTU_FF_ESI           (1u << 10)
#define CTU_FF_RWCNT(v)      (((v) >> 11) & 0x1Fu)   /* words after FORMAT */
#define CTU_ID_BASE_SHIFT    18          /* 11-bit base ID in [28:18] */
#define CTU_ID_EXT_MASK      0x1FFFFFFFu

#endif
