/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * NV11 / NV15 register map: only what this driver touches.
 *
 * Offsets, bitfields and init values follow Linux 6.12 nouveau (nvkm), which
 * is the reference for every sequence in this driver. Fields that nouveau does
 * not name are marked [rnndb] and come from the envytools register database.
 */
#ifndef NV11DRM_HW_H
#define NV11DRM_HW_H

#include <linux/bits.h>

/* ------------------------------------------------------------------- PMC */
#define NV_PMC_BOOT_0				0x000000
#define NV_PMC_INTR_0				0x000100
#define   NV_PMC_INTR_PFIFO			BIT(8)
#define   NV_PMC_INTR_PGRAPH			BIT(12)
#define   NV_PMC_INTR_PVIDEO			BIT(16)
#define   NV_PMC_INTR_PTIMER			BIT(20)
#define   NV_PMC_INTR_PCRTC0			BIT(24)
#define   NV_PMC_INTR_PCRTC1			BIT(25)	/* NV11 twin head */
#define   NV_PMC_INTR_PBUS			BIT(28)
#define NV_PMC_INTR_EN_0			0x000140
#define NV_PMC_ENABLE				0x000200
#define   NV_PMC_ENABLE_PFIFO			BIT(8)
#define   NV_PMC_ENABLE_PGRAPH			BIT(12)
#define   NV_PMC_ENABLE_PTIMER			BIT(16)

/* ------------------------------------------------------------------ PBUS */
#define NV_PBUS_INTR_0				0x001100
#define NV_PBUS_GPIO_INTR			0x001104
#define NV_PBUS_INTR_EN_0			0x001140
#define   NV_PBUS_INTR_BUS_ERROR		BIT(0)
#define NV_PBUS_GPIO_INTR_EN			0x001144
#define NV_PBUS_PCI(reg)			(0x001800 + (reg))	/* config mirror */
#define   NV_PCI_COMMAND			0x04
#define   NV_PCI_AGP_COMMAND			0x4c
#define   NV_PCI_ROM_SHADOW			0x50

/* ----------------------------------------------------------------- PFIFO */
#define NV_PFIFO_DELAY_0			0x002040
#define NV_PFIFO_DMA_TIMESLICE			0x002044
#define NV_PFIFO_INTR_0				0x002100
#define NV_PFIFO_INTR_EN_0			0x002140
#define   NV_PFIFO_INTR_CACHE_ERROR		BIT(0)
#define   NV_PFIFO_INTR_RUNOUT			BIT(4)
#define   NV_PFIFO_INTR_RUNOUT_OVERFLOW		BIT(8)
#define   NV_PFIFO_INTR_DMA_PUSHER		BIT(12)
#define   NV_PFIFO_INTR_DMA_PT			BIT(16)
#define   NV_PFIFO_INTR_SEMAPHORE		BIT(20)
#define   NV_PFIFO_INTR_ACQUIRE_TIMEOUT		BIT(24)
#define NV_PFIFO_RAMHT				0x002210
#define   NV_PFIFO_RAMHT_SEARCH_128		(0x03 << 24)
#define NV_PFIFO_RAMFC				0x002214
#define NV_PFIFO_RAMRO				0x002218
#define NV_PFIFO_RUNOUT_STATUS			0x002400
#define   NV_PFIFO_RUNOUT_STATUS_EMPTY		BIT(4)	/* [rnndb] */
#define NV_PFIFO_CACHES				0x002500
#define   NV_PFIFO_CACHES_REASSIGN		BIT(0)
#define   NV_PFIFO_CACHES_DMA_SUSPEND_BUSY	BIT(4)	/* [rnndb] */
#define NV_PFIFO_MODE				0x002504
#define NV_PFIFO_CACHE1_PUSH0			0x003200
#define NV_PFIFO_CACHE1_PUSH1			0x003204
#define NV_PFIFO_CACHE1_PUT			0x003210
#define NV_PFIFO_CACHE1_STATUS			0x003214
#define   NV_PFIFO_CACHE1_STATUS_EMPTY		BIT(4)	/* [rnndb] */
#define NV_PFIFO_CACHE1_DMA_PUSH		0x003220
#define   NV_PFIFO_CACHE1_DMA_PUSH_ACCESS	BIT(0)
#define   NV_PFIFO_CACHE1_DMA_PUSH_BUSY		BIT(4)	/* [rnndb] */
#define NV_PFIFO_CACHE1_DMA_FETCH		0x003224
#define   NV_PFIFO_DMA_FETCH_TRIG_128_BYTES	0x00000078
#define   NV_PFIFO_DMA_FETCH_SIZE_128_BYTES	0x00006000
#define   NV_PFIFO_DMA_FETCH_MAX_REQS_8		0x00080000
#define NV_PFIFO_CACHE1_DMA_STATE		0x003228
#define NV_PFIFO_CACHE1_DMA_INSTANCE		0x00322c
#define NV_PFIFO_CACHE1_DMA_PUT			0x003240
#define NV_PFIFO_CACHE1_DMA_GET			0x003244
#define NV_PFIFO_CACHE1_REF_CNT			0x003248
#define NV_PFIFO_CACHE1_PULL0			0x003250
#define   NV_PFIFO_CACHE1_PULL0_ACCESS		BIT(0)
#define   NV_PFIFO_CACHE1_PULL0_HASH_FAILED	BIT(4)
#define   NV_PFIFO_CACHE1_PULL0_HASH_BUSY	BIT(12)
#define NV_PFIFO_CACHE1_PULL1			0x003254
#define NV_PFIFO_CACHE1_HASH			0x003258
#define NV_PFIFO_CACHE1_SEMAPHORE		0x00326c
#define NV_PFIFO_CACHE1_GET			0x003270
#define NV_PFIFO_CACHE1_ENGINE			0x003280
#define NV_PFIFO_CACHE1_DMA_DCOUNT		0x0032a0
#define NV_PFIFO_CACHE1_METHOD(i)		(0x003800 + (i) * 8)
#define NV_PFIFO_CACHE1_DATA(i)			(0x003804 + (i) * 8)

/* 32 channels; the last one is the hardware's "no channel" marker. */
#define NV10_PFIFO_CHID_MASK			0x1f
#define NV10_PFIFO_CHID_INVALID			0x1f

/* ---------------------------------------------------------------- PVIDEO */
#define NV_PVIDEO_INTR				0x008100
#define NV_PVIDEO_INTR_EN			0x008140

/* ---------------------------------------------------------------- PTIMER */
#define NV_PTIMER_INTR_0			0x009100
#define NV_PTIMER_INTR_EN_0			0x009140
#define NV_PTIMER_NUMERATOR			0x009200
#define NV_PTIMER_DENOMINATOR			0x009210

/* ------------------------------------------------------------------- PFB */
#define NV_PFB_CFG0				0x100200
#define   NV_PFB_CFG0_DDR			BIT(0)
#define   NV_PFB_CFG0_WIDTH			GENMASK(5, 4)	/* [rnndb] */
#define   NV_PFB_CFG0_WIDTH_64			0
#define   NV_PFB_CFG0_WIDTH_128			1
#define   NV_PFB_CFG0_WIDTH_32			2
#define NV_PFB_CFG1				0x100204
#define NV_PFB_CSTATUS				0x10020c
#define   NV_PFB_CSTATUS_SIZE			0xff000000
#define NV_PFB_TILE(i)				(0x100240 + (i) * 0x10)
#define   NV_PFB_TILE_ENABLE			BIT(31)
#define NV_PFB_TLIMIT(i)			(0x100244 + (i) * 0x10)
#define NV_PFB_TSIZE(i)				(0x100248 + (i) * 0x10)
#define NV_PFB_TSTATUS(i)			(0x10024c + (i) * 0x10)
#define   NV_PFB_TSTATUS_VALID			BIT(31)		/* [rnndb] */
#define NV11_TILE_REGIONS			8
#define NV11_TILE_ALIGN				0x4000
#define NV11_TILE_PITCH_MAX			0xe000

/* --------------------------------------------------------------- PEXTDEV */
#define NV_PEXTDEV_BOOT_0			0x101000
#define   NV_PEXTDEV_BOOT_0_RAM_WIDTH_128	BIT(4)	/* dispnv04/arb.c */
#define   NV_PEXTDEV_BOOT_0_CRYSTAL_14318	BIT(6)	/* else 13.5 MHz */

/* ---------------------------------------------------------------- PGRAPH */
#define NV_PGRAPH_DEBUG_0			0x400080
#define NV_PGRAPH_DEBUG_1			0x400084
#define NV_PGRAPH_DEBUG_2			0x400088
#define NV_PGRAPH_DEBUG_3			0x40008c
#define NV_PGRAPH_DEBUG_4			0x400090
#define NV_PGRAPH_INTR				0x400100
#define   NV_PGRAPH_INTR_NOTIFY			BIT(0)
#define   NV_PGRAPH_INTR_CONTEXT_SWITCH		BIT(12)
#define   NV_PGRAPH_INTR_ERROR			BIT(20)
#define NV_PGRAPH_NSTATUS			0x400104
#define NV_PGRAPH_NSOURCE			0x400108
#define   NV_PGRAPH_NSOURCE_NOTIFICATION	BIT(0)
#define NV_PGRAPH_INTR_EN			0x400140
#define NV_PGRAPH_CTX_CONTROL			0x400144
#define   NV_PGRAPH_CTX_CONTROL_CHID_VALID	BIT(16)
#define NV_PGRAPH_CTX_USER			0x400148
#define NV_PGRAPH_CTX_SWITCH(i)			(0x40014c + (i) * 4)
#define NV_PGRAPH_CTX_CACHE(subc, word)		(0x400160 + (subc) * 4 + (word) * 0x20)
#define NV_PGRAPH_XY_LOGIC_MISC0		0x400514
#define NV_PGRAPH_STATUS			0x400700
#define NV_PGRAPH_TRAPPED_ADDR			0x400704
#define NV_PGRAPH_TRAPPED_DATA			0x400708
#define NV_PGRAPH_STATE				0x400714
#define NV_PGRAPH_FIFO				0x400720
#define   NV_PGRAPH_FIFO_ACCESS			BIT(0)
#define NV_PGRAPH_FFINTFC_ST2			0x400764
#define NV_PGRAPH_TILE(i)			(0x400b00 + (i) * 0x10)
#define NV_PGRAPH_TLIMIT(i)			(0x400b04 + (i) * 0x10)
#define NV_PGRAPH_TSIZE(i)			(0x400b08 + (i) * 0x10)
#define NV_PGRAPH_XFMODE0			0x400f40
#define NV_PGRAPH_XFMODE1			0x400f44
#define NV_PGRAPH_PIPE_ADDRESS			0x400f50
#define NV_PGRAPH_PIPE_DATA			0x400f54

/* ----------------------------------------------------------------- PCRTC */
#define NV_PCRTC_INTR_0(head)			(0x600100 + (head) * 0x2000)
#define   NV_PCRTC_INTR_VBLANK			BIT(0)
#define NV_PCRTC_INTR_EN_0(head)		(0x600140 + (head) * 0x2000)

/*
 * Display registers of head 0, the one wired to the VGA connector. Head 1 has
 * its own copy 0x2000 higher; this driver leaves it exactly as it found it.
 */
#define NV_PCRTC_START				0x600800	/* byte offset in VRAM */
#define NV_PCRTC_CONFIG				0x600804
#define   NV_PCRTC_CONFIG_START_HSYNC		2	/* START is latched every line */
#define NV_PCRTC_RASTER				0x600808	/* measured on rev b2 */
#define   NV_PCRTC_RASTER_LINE			0x000007ff
#define   NV_PCRTC_RASTER_VBLANK		BIT(16)
#define NV_PCRTC_CURSOR_CONFIG			0x600810
#define   NV_PCRTC_CURSOR_CONFIG_NV11		0x04011100	/* 64x64, PNVM, 32 bpp */
#define NV_PCRTC_830				0x600830
#define NV_PCRTC_834				0x600834
#define NV_PCRTC_ENGINE_CTRL			0x600860
#define   NV_PCRTC_ENGINE_CTRL_I2C		BIT(4)

/* ------------------------------------------- VGA registers through BAR0 */
#define NV_PRMVIO_MISC_WR			0x0c03c2
#define NV_PRMVIO_SRX				0x0c03c4
#define NV_PRMVIO_SR				0x0c03c5
#define NV_PRMVIO_MISC_RD			0x0c03cc
#define NV_PRMVIO_GRX				0x0c03ce
#define NV_PRMVIO_GR				0x0c03cf
#define NV_PRMCIO_ARX				0x6013c0	/* also the write port */
#define NV_PRMCIO_AR_RD				0x6013c1
#define NV_PRMCIO_CRX(head)			(0x6013d4 + (head) * 0x2000)
#define NV_PRMCIO_CR(head)			(0x6013d5 + (head) * 0x2000)
#define NV_PRMCIO_INP0				0x6013da	/* read resets the AR flip-flop */
#define NV_PRMDIO_PIXEL_MASK			0x6813c6
#define NV_PRMDIO_READ_ADDR			0x6813c7
#define NV_PRMDIO_WRITE_ADDR			0x6813c8
#define NV_PRMDIO_DATA				0x6813c9

/* Extended CRTC registers, names from dispnv04/nvreg.h */
#define NV_CR_RPC0				0x19	/* 7:5 pitch 10:8 */
#define NV_CR_RPC1				0x1a	/* 7:6 sync off, 2 "large" */
#define NV_CR_FF				0x1b	/* fifo burst */
#define NV_CR_ENH				0x1c
#define NV_CR_LOCK				0x1f
#define   NV_CR_LOCK_UNLOCK			0x57
#define   NV_CR_LOCK_LOCK			0x99
#define NV_CR_FFLWM				0x20	/* fifo low watermark */
#define NV_CR_LSR				0x25
#define NV_CR_PIXEL				0x28	/* 0 VGA, 2 16 bpp, 3 32 bpp */
#define NV_CR_HEB				0x2d
#define NV_CR_OWNER_COMMIT			0x2e
#define NV_CR_ILACE				0x39
#define NV_CR_SCRATCH3				0x3b
#define NV_CR_SCRATCH4				0x3c
#define NV_CR_DDC_SENSE				0x3e
#define NV_CR_DDC_DRIVE				0x3f
#define NV_CR_EBR				0x41
#define NV_CR_OWNER				0x44
#define NV_CR_CSB				0x45
#define NV_CR_4B				0x4b
#define NV_CR_TVOUT_LATENCY			0x52

/* --------------------------------------------------------------- PRAMDAC */
#define NV_PRAMDAC_CURSYNC			0x680404
#define NV_PRAMDAC_NVPLL			0x680500
#define NV_PRAMDAC_MPLL				0x680504
#define NV_PRAMDAC_VPLL1			0x680508
#define NV_PRAMDAC_PLL_SELECT			0x68050c
#define   NV_PRAMDAC_PLL_SELECT_PROG		0x00000500	/* MPLL and NVPLL */
#define   NV_PRAMDAC_PLL_SELECT_VPLL1		0x10000200
#define   NV_PRAMDAC_PLL_SELECT_TV		0x001f0000
#define NV_PRAMDAC_VPLL2			0x680520
#define NV_PRAMDAC_SEL_CLK			0x680524
#define NV_PRAMDAC_GENERAL_CONTROL		0x680600
#define   NV_PRAMDAC_GENERAL_PIXMIX_ON		0x00000030
#define   NV_PRAMDAC_GENERAL_VGA_STATE_SEL	0x00000100
#define   NV_PRAMDAC_GENERAL_ALT_MODE		0x00001000	/* 565, not 555 */
#define   NV_PRAMDAC_GENERAL_BPC_8		0x00100000
#define   NV_PRAMDAC_GENERAL_PIPE_LONG		0x20000000
#define NV_PRAMDAC_TEST_CONTROL			0x680608
#define   NV_PRAMDAC_TEST_CONTROL_RUN		0xf0000000
#define NV_PRAMDAC_TV_SETUP			0x680700
#define NV_PRAMDAC_FP_TG_CONTROL		0x680848
#define   NV_PRAMDAC_FP_TG_ON			0x10000011
#define   NV_PRAMDAC_FP_TG_OFF			0x20000022

/*
 * The four VGA planes live interleaved in the first 256 KiB of VRAM: plane p,
 * offset o is byte 4 * o + p. Never handed out, so text and font survive.
 */
#define NV11_VGA_PLANES_SIZE			0x040000

/* -------------------------------------------- PRAMIN (top 512 KiB of VRAM) */
#define NV_PRAMIN				0x700000	/* backwards, by 16-byte units */
#define NV_PRAMIN_SIZE				0x080000
#define NV_RAMHT_BASE				0x010000	/* below: VBIOS image */
#define NV_RAMHT_SIZE				0x008000
#define NV_RAMHT_BITS				12		/* 4096 8-byte slots */
#define NV_RAMHT_SEARCH				128
#define NV_RAMFC_BASE				0x018000
#define NV_RAMFC_SIZE				0x000800
#define NV_RAMFC_STRIDE				0x20
#define NV_RAMRO_BASE				0x018800
#define NV_RAMRO_SIZE				0x000200
#define NV_INST_HEAP_BASE			0x018a00
#define NV_INST_HEAP_SIZE			(NV_PRAMIN_SIZE - NV_INST_HEAP_BASE)

/* NV10-style RAMFC entry */
#define NV10_RAMFC_DMA_PUT			0x00
#define NV10_RAMFC_DMA_GET			0x04
#define NV10_RAMFC_REF_CNT			0x08
#define NV10_RAMFC_DMA_INSTANCE			0x0c	/* 31:16 = DMA_DCOUNT */
#define NV10_RAMFC_DMA_STATE			0x10
#define NV10_RAMFC_DMA_FETCH			0x14
#define NV10_RAMFC_ENGINE			0x18
#define NV10_RAMFC_PULL1			0x1c

/* RAMHT context word */
#define NV_RAMHT_CTX_VALID			BIT(31)
#define NV_RAMHT_CTX_CHID_SHIFT			24
#define NV_RAMHT_CTX_ENGINE_SHIFT		16
#define NV_RAMHT_ENGINE_SW			0	/* also DMA objects */
#define NV_RAMHT_ENGINE_GR			1

/* DMA objects (nvkm/engine/dma/usernv04.c, nvkm/subdev/mmu/vmmnv04.c) */
#define NV_DMA_IN_MEMORY			0x0000003d
#define NV_DMA_FLAGS_VRAM_LINEAR		0x00003000
#define NV_DMA_FLAGS_AGP_LINEAR			0x00033000	/* PCI, no snoop */
#define NV_DMA_PAGE_RW				0x00000002
#define NV_DMA_PCI_PAGE_TABLE			0x0002103d	/* PCI, RW, PT, !linear */
#define NV_DMA_PTE_PRESENT_RW			0x00000003

/* ----------------------------------------------------------------- USERD */
#define NV_USERD(chid)				(0x800000 + (chid) * 0x10000)

/* Smallest BAR0 that covers PRAMIN and all USERD areas. */
#define NV_MMIO_SIZE				0x1000000

#endif /* NV11DRM_HW_H */
