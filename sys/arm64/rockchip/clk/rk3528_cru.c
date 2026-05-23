/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <machine/bus.h>

#include <dev/fdt/simplebus.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <dev/extres/clk/clk_div.h>
#include <dev/extres/clk/clk_fixed.h>
#include <dev/extres/clk/clk_mux.h>

#include <arm64/rockchip/clk/rk_cru.h>
#include <contrib/device-tree/include/dt-bindings/clock/rk3528-cru.h>

/*
 * RK3528 CRU register layout.
 *
 * CRU base: 0xff4a0000, size 0x30000 (includes PMU_CRU @ +0x10000
 * and PCIe_CRU @ +0x20000).
 *
 * PLL registers  (5 x 32-bit per PLL):
 *   APLL:  PLL_CON(0..4)          mode_shift=0
 *   CPLL:  PLL_CON(8..12)         mode_shift=2
 *   GPLL:  PLL_CON(24..28)        mode_shift=4
 *   PPLL:  PCIe PLL_CON(32..36)   mode_shift=6  (offset +0x20000)
 *   DPLL:  DDRPHY PLL_CON(16..20)               (offset +0x28000)
 *
 * MODE_CON:    offset 0x280
 * CLKSEL_CON:  0x300 + (n * 4)   [91 registers: 0-90]
 * CLKGATE_CON: 0x800 + (n * 4)   [46 registers: 0-45]
 * SOFTRST_CON: 0xA00 + (n * 4)   [47 registers: 0-46]
 *
 * PMU_CRU sub-region (+0x10000):
 *   PMU_CLKSEL_CON:  0x10300 + (n * 4)  [3 registers: 0-2]
 *   PMU_CLKGATE_CON: 0x10800 + (n * 4)  [3 registers: 0-2]
 *   PMU_SOFTRST_CON: 0x10A00 + (n * 4)  [3 registers: 0-2]
 *
 * DDRPHY_CRU sub-region (+0x28000):
 *   DDRPHY_MODE_CON: 0x28280
 *
 * U-Boot reference: cru_rk3528.h, clk_rk3528.c
 * Linux reference:   rk3528.dtsi, rk3528-cru.h
 */

#define	RK3528_PLL_CON(x)		((x) * 0x4)
#define	RK3528_MODE_CON			0x280
#define	CRU_CLKSEL_CON(x)		((x) * 0x4 + 0x300)
#define	CRU_CLKGATE_CON(x)		((x) * 0x4 + 0x800)
#define	CRU_SOFTRST_CON(x)		((x) * 0x4 + 0xA00)

/* PPLL in PCIe CRU region */
#define	RK3528_PCIE_PLL_CON(x)		((x) * 0x4 + 0x20000)

/* PMU CRU region (I2C2 clock mux) */
#define	RK3528_PMU_CLKSEL_CON(x)	((x) * 0x4 + 0x10300)
#define	RK3528_PMU_CLKGATE_CON(x)	((x) * 0x4 + 0x10800)
#define	RK3528_PMU_SOFTRST_CON(x)	((x) * 0x4 + 0x10A00)

#define	RK_PLLRATE(_hz, _ref, _fb, _post1, _post2, _dspd)		\
{									\
	.freq = _hz,							\
	.refdiv = _ref,							\
	.fbdiv = _fb,							\
	.postdiv1 = _post1,						\
	.postdiv2 = _post2,						\
	.dsmpd = _dspd,							\
}

#define	RK_PLL(_id, _name, _pnames, _off, _shift)			\
{									\
	.type = RK3328_CLK_PLL,						\
	.clk.pll = &(struct rk_clk_pll_def) {				\
		.clkdef.id = _id,					\
		.clkdef.name = _name,					\
		.clkdef.parent_names = _pnames,				\
		.clkdef.parent_cnt = nitems(_pnames),			\
		.clkdef.flags = CLK_NODE_STATIC_STRINGS,		\
		.base_offset = _off,					\
		.mode_reg = RK3528_MODE_CON,				\
		.mode_shift = _shift,					\
		.rates = rk3528_pll_rates,				\
	},								\
}

/*
 * PLL rate table for RK3528.
 *
 * [FRAC PLL]: GPLL, PPLL, DPLL — VCO range [950, 3800] MHz
 * [INT PLL]:  CPLL, APLL    — VCO range [475, 1900] MHz
 * [PPLL]: normal mode only.
 *
 * From U-Boot drivers/clk/rockchip/clk_rk3528.c.
 */
static struct rk_clk_pll_rate rk3528_pll_rates[] = {
	/* _mhz, _refdiv, _fbdiv, _postdiv1, _postdiv2, _dsmpd */
	RK_PLLRATE(1896000000, 1, 79, 1, 1, 1),
	RK_PLLRATE(1800000000, 1, 75, 1, 1, 1),
	RK_PLLRATE(1704000000, 1, 71, 1, 1, 1),
	RK_PLLRATE(1608000000, 1, 67, 1, 1, 1),
	RK_PLLRATE(1512000000, 1, 63, 1, 1, 1),
	RK_PLLRATE(1416000000, 1, 59, 1, 1, 1),
	RK_PLLRATE(1296000000, 1, 54, 1, 1, 1),
	RK_PLLRATE(1200000000, 1, 50, 1, 1, 1),
	RK_PLLRATE(1188000000, 1, 99, 2, 1, 1),	/* GPLL default */
	RK_PLLRATE(1092000000, 2, 91, 1, 1, 1),
	RK_PLLRATE(1008000000, 1, 42, 1, 1, 1),
	RK_PLLRATE(1000000000, 1, 125, 3, 1, 1),	/* PPLL default */
	RK_PLLRATE(996000000, 2, 83, 1, 1, 1),		/* CPLL default */
	RK_PLLRATE(960000000, 1, 40, 1, 1, 1),
	RK_PLLRATE(912000000, 1, 76, 2, 1, 1),
	RK_PLLRATE(816000000, 1, 68, 2, 1, 1),
	RK_PLLRATE(600000000, 1, 50, 2, 1, 1),		/* APLL init */
	RK_PLLRATE(594000000, 2, 99, 2, 1, 1),
	RK_PLLRATE(408000000, 1, 68, 2, 2, 1),
	RK_PLLRATE(312000000, 1, 78, 6, 1, 1),
	RK_PLLRATE(216000000, 1, 72, 4, 2, 1),
	RK_PLLRATE(96000000, 1, 24, 3, 2, 1),
	{ /* sentinel */ },
};

/* Parent clock lists */
PLIST(mux_pll_p) = { "xin24m" };

/* UART mux: integer_div, frac_div, xin24m */
PLIST(sclk_uart_p) = { "xin24m", "xin24m", "xin24m", "xin24m" };

/* 250M/500M matrix mux: gpll or cpll */
PLIST(gpll_cpll_p) = { "gpll", "cpll" };

/* I2C/SPI mux: 200M, 100M, 50M, xin24m */
PLIST(clk_i2c_p) = { "clk_matrix_200m_src", "clk_matrix_100m_src",
    "clk_matrix_50m_src", "xin24m" };

/* PWM mux: 100M, 50M, xin24m */
PLIST(clk_pwm_p) = { "clk_matrix_100m_src", "clk_matrix_50m_src", "xin24m" };

/* EMMC/SDMMC mux: gpll, cpll, xin24m */
PLIST(clk_emmc_p) = { "gpll", "cpll", "xin24m" };

/* Crypto mux: 300M, 200M, 100M, xin24m */
PLIST(clk_crypto_p) = { "clk_matrix_300m_src", "clk_matrix_200m_src",
    "clk_matrix_100m_src", "xin24m" };

/* SFC mux: gpll, cpll, xin24m */
PLIST(sclk_sfc_p) = { "gpll", "cpll", "xin24m" };

static struct rk_clk rk3528_clks[] = {
	/* External clocks */
	LINK("xin24m"),

	/* PLLs */
	RK_PLL(PLL_APLL, "apll", mux_pll_p, RK3528_PLL_CON(0), 0),
	RK_PLL(PLL_CPLL, "cpll", mux_pll_p, RK3528_PLL_CON(8), 2),
	RK_PLL(PLL_GPLL, "gpll", mux_pll_p, RK3528_PLL_CON(24), 4),
	RK_PLL(PLL_PPLL, "ppll", mux_pll_p, RK3528_PCIE_PLL_CON(32), 6),

	/* ARMCLK: skip for MVP — U-Boot already configured CPU PLL */
	LINK("armclk"),

	FFACT(XIN_OSC0_HALF, "xin_osc0_half", "xin24m", 1, 2),

	/*
	 * Matrix source clocks.
	 *   CON00: 50M (cpll, div[7:2]) | 100M (cpll, div[12:7])
	 *   CON01: 150M (gpll, div[4:0]) | 200M (gpll, div[9:5]) | 250M (mux15, div[14:10])
	 *   CON02: 300M (gpll, div[4:0]) | 339M (gpll, div[9:5]) | 400M (gpll, div[14:10])
	 *   CON03: 500M (mux11, div[10:6])
	 *   CON04: 600M (gpll, div[4:0])
	 */
	CDIV(CLK_MATRIX_50M_SRC, "clk_matrix_50m_src", "cpll", 0, 0, 2, 5),
	CDIV(CLK_MATRIX_100M_SRC, "clk_matrix_100m_src", "cpll", 0, 0, 7, 5),

	CDIV(CLK_MATRIX_150M_SRC, "clk_matrix_150m_src", "gpll", 0, 1, 0, 5),
	CDIV(CLK_MATRIX_200M_SRC, "clk_matrix_200m_src", "gpll", 0, 1, 5, 5),
	COMP(CLK_MATRIX_250M_SRC, "clk_matrix_250m_src", gpll_cpll_p, 0, 1, 10, 5, 15, 1),

	CDIV(CLK_MATRIX_300M_SRC, "clk_matrix_300m_src", "gpll", 0, 2, 0, 5),
	CDIV(CLK_MATRIX_339M_SRC, "clk_matrix_339m_src", "gpll", 0, 2, 5, 5),
	CDIV(CLK_MATRIX_400M_SRC, "clk_matrix_400m_src", "gpll", 0, 2, 10, 5),

	COMP(CLK_MATRIX_500M_SRC, "clk_matrix_500m_src", gpll_cpll_p, 0, 3, 6, 5, 11, 1),

	CDIV(CLK_MATRIX_600M_SRC, "clk_matrix_600m_src", "gpll", 0, 4, 0, 5),

	/*
	 * UART clocks. Each UART uses 3 consecutive CLKSEL_CON registers:
	 *   CON(N+0): integer divider (5-bit), CON(N+1): frac divider,
	 *   CON(N+2): mux (2-bit: integer, frac, xin24m)
	 *
	 * UART0: CON04/05/06   UART1: CON06/07/08   UART2: CON08/09/10
	 * UART3: CON10/11/12   UART4: CON12/13/14   UART5: CON14/15/16
	 * UART6: CON16/17/18   UART7: CON18/19/20
	 */
	CDIV(CLK_UART0_SRC, "clk_uart0_src", "gpll", 0, 4, 5, 5),
	FRACT(CLK_UART0_FRAC, "clk_uart0_frac", "gpll", 0, 5),
	MUX(SCLK_UART0, "sclk_uart0", sclk_uart_p, 0, 6, 0, 2),

	CDIV(CLK_UART1_SRC, "clk_uart1_src", "gpll", 0, 6, 2, 5),
	FRACT(CLK_UART1_FRAC, "clk_uart1_frac", "gpll", 0, 7),
	MUX(SCLK_UART1, "sclk_uart1", sclk_uart_p, 0, 8, 0, 2),

	CDIV(CLK_UART2_SRC, "clk_uart2_src", "gpll", 0, 8, 2, 5),
	FRACT(CLK_UART2_FRAC, "clk_uart2_frac", "gpll", 0, 9),
	MUX(SCLK_UART2, "sclk_uart2", sclk_uart_p, 0, 10, 0, 2),

	CDIV(CLK_UART3_SRC, "clk_uart3_src", "gpll", 0, 10, 2, 5),
	FRACT(CLK_UART3_FRAC, "clk_uart3_frac", "gpll", 0, 11),
	MUX(SCLK_UART3, "sclk_uart3", sclk_uart_p, 0, 12, 0, 2),

	CDIV(CLK_UART4_SRC, "clk_uart4_src", "gpll", 0, 12, 2, 5),
	FRACT(CLK_UART4_FRAC, "clk_uart4_frac", "gpll", 0, 13),
	MUX(SCLK_UART4, "sclk_uart4", sclk_uart_p, 0, 14, 0, 2),

	CDIV(CLK_UART5_SRC, "clk_uart5_src", "gpll", 0, 14, 2, 5),
	FRACT(CLK_UART5_FRAC, "clk_uart5_frac", "gpll", 0, 15),
	MUX(SCLK_UART5, "sclk_uart5", sclk_uart_p, 0, 16, 0, 2),

	CDIV(CLK_UART6_SRC, "clk_uart6_src", "gpll", 0, 16, 2, 5),
	FRACT(CLK_UART6_FRAC, "clk_uart6_frac", "gpll", 0, 17),
	MUX(SCLK_UART6, "sclk_uart6", sclk_uart_p, 0, 18, 0, 2),

	CDIV(CLK_UART7_SRC, "clk_uart7_src", "gpll", 0, 18, 2, 5),
	FRACT(CLK_UART7_FRAC, "clk_uart7_frac", "gpll", 0, 19),
	MUX(SCLK_UART7, "sclk_uart7", sclk_uart_p, 0, 20, 0, 2),

	/*
	 * I2C clocks. Clock mux select from: 200M, 100M, 50M, xin24m.
	 *   I2C0: CON79 bits13:11   I2C1: CON79 bits11:9
	 *   I2C2: PMU_CON00 bits1:0  I2C3: CON63 bits14:12
	 *   I2C4: CON85 bits15:13    I2C5: CON63 bits11:9
	 *   I2C6: CON64 bits1:0      I2C7: CON85 bits1:0
	 */
	MUX(0, "clk_i2c0_src", clk_i2c_p, 0, 79, 11, 2),
	MUX(0, "clk_i2c1_src", clk_i2c_p, 0, 79, 9, 2),
	/* I2C2 in PMU CRU @ offset 0x10300 */
	MUXRAW(0, "clk_i2c2_src", clk_i2c_p, 0,
	    RK3528_PMU_CLKSEL_CON(0), 0, 2),
	MUX(0, "clk_i2c3_src", clk_i2c_p, 0, 63, 12, 2),
	MUX(0, "clk_i2c4_src", clk_i2c_p, 0, 85, 13, 2),
	MUX(0, "clk_i2c5_src", clk_i2c_p, 0, 63, 9, 2),
	MUX(0, "clk_i2c6_src", clk_i2c_p, 0, 64, 0, 2),
	MUX(0, "clk_i2c7_src", clk_i2c_p, 0, 85, 0, 2),

	/* SPI clocks. Same mux as I2C.
	 *   SPI0: CON79 bits15:13   SPI1: CON63 bits12:10
	 */
	MUX(0, "clk_spi0_src", clk_i2c_p, 0, 79, 13, 2),
	MUX(0, "clk_spi1_src", clk_i2c_p, 0, 63, 10, 2),

	/* PWM clocks. Mux: 100M, 50M, xin24m.
	 *   PWM0: CON44 bits7:6     PWM1: CON44 bits9:8
	 */
	MUX(0, "clk_pwm0_src", clk_pwm_p, 0, 44, 6, 2),
	MUX(0, "clk_pwm1_src", clk_pwm_p, 0, 44, 8, 2),

	/* GMAC0: CON84 bits8:3 divider from gpll */
	CDIV(CLK_GMAC0_SRC, "clk_gmac0_src", "gpll", 0, 84, 3, 6),
	/* GMAC1: CON66 bits5:0 divider from gpll */
	CDIV(0, "clk_gmac1_src", "gpll", 0, 66, 0, 6),
	/* GMAC1 25M: CON60 bits9:2 divider */
	CDIV(0, "clk_gmac1_25m", "gpll", 0, 60, 2, 8),

	/* EMMC: CON62 cclk (div 5:0, sel 7:6) + bclk (sel 9:8) */
	COMP(CCLK_SRC_EMMC, "cclk_src_emmc", clk_emmc_p, 0, 62, 0, 6, 6, 2),
	MUX(0, "bclk_emmc_src", clk_i2c_p, 0, 62, 8, 2),

	/* SDMMC: CON85 cclk (div 5:0, sel 7:6) */
	COMP(CCLK_SRC_SDMMC0, "cclk_src_sdmmc0", clk_emmc_p, 0, 85, 0, 6, 6, 2),

	/* SDIO0/SDIO1: register offsets not fully verified, use LINK */
	LINK("cclk_src_sdio0"),
	LINK("cclk_src_sdio1"),

	/* VOP display clocks */
	CDIV(ACLK_VOP_ROOT, "aclk_vop_root", "gpll", 0, 83, 12, 3),
	CDIV(DCLK_VOP0, "dclk_vop0", "gpll", 0, 32, 2, 8),

	/* Crypto clocks. Mux: 300M, 200M, 100M, xin24m.
	 *   CORE: CON43 bits15:14   PKA: CON44 bits1:0
	 */
	MUX(0, "clk_core_crypto_src", clk_crypto_p, 0, 43, 14, 2),
	MUX(0, "clk_pka_crypto_src", clk_crypto_p, 0, 44, 0, 2),

	/* SFC: CON61 (div 11:6, sel 13:12) */
	COMP(SCLK_SFC, "sclk_sfc", sclk_sfc_p, 0, 61, 6, 6, 12, 2),

	/* SARADC / TSADC: CON74 */
	CDIV(0, "clk_saradc_src", "xin24m", 0, 74, 0, 3),
	CDIV(0, "clk_tsadc_src", "xin24m", 0, 74, 3, 5),

	/* PCIe PPLL matrix dividers: PCIe CLKSEL_CON01 (in PCIe CRU @ +0x20000).
	 * 50M: div[11:7], 100M: div[15:11]. Both from PPLL.
	 * Use CON index relative to CLKSEL base (1 = PCIE_CLKSEL_CON01).
	 */
	CDIV(CLK_PPLL_50M_MATRIX, "clk_ppll_50m_matrix", "ppll", 0, 1, 7, 5),
	CDIV(CLK_PPLL_100M_MATRIX, "clk_ppll_100m_matrix", "ppll", 0, 1, 11, 5),

	/* PPLL 125M: CON60 bits14:10 divider from PPLL */
	CDIV(CLK_PPLL_125M_MATRIX, "clk_ppll_125m_matrix", "ppll", 0, 60, 10, 5),

	/* Timer root */
	FRATE(CLK_TIMER_ROOT, "clk_timer_root", 24000000),
};

static struct rk_cru_gate rk3528_gates[] = {
	/*
	 * Gate register layout: CLKGATE_CON(0..45) at 0x800.
	 * Use id=0 for gates without a dedicated dt-bindings clock ID
	 * (they gate the parent clock transparently).
	 */

	/* CLKGATE_CON00: bus clocks */
	GATE(ACLK_BUS_ROOT, "aclk_bus_root", "clk_matrix_300m_src", 0, 2),
	GATE(HCLK_BUS_ROOT, "hclk_bus_root", "clk_matrix_150m_src", 0, 1),
	GATE(PCLK_BUS_ROOT, "pclk_bus_root", "clk_matrix_100m_src", 0, 0),

	/* CLKGATE_CON01 */
	GATE(PCLK_BUS_GRF, "pclk_bus_grf", "pclk_bus_root", 1, 0),

	/* CLKGATE_CON02: GPIO */
	GATE(PCLK_GPIO0, "pclk_gpio0", "pclk_bus_root", 2, 0),
	GATE(PCLK_GPIO1, "pclk_gpio1", "pclk_bus_root", 2, 1),
	GATE(PCLK_GPIO2, "pclk_gpio2", "pclk_bus_root", 2, 2),
	GATE(PCLK_GPIO3, "pclk_gpio3", "pclk_bus_root", 2, 3),
	GATE(PCLK_GPIO4, "pclk_gpio4", "pclk_bus_root", 2, 4),

	/* CLKGATE_CON03: UART gates */
	GATE(PCLK_UART0, "pclk_uart0", "pclk_bus_root", 3, 0),
	GATE(0, "sclk_uart0_gate", "sclk_uart0", 3, 1),
	GATE(PCLK_UART1, "pclk_uart1", "pclk_bus_root", 3, 2),
	GATE(0, "sclk_uart1_gate", "sclk_uart1", 3, 3),
	GATE(PCLK_UART2, "pclk_uart2", "pclk_bus_root", 3, 4),
	GATE(0, "sclk_uart2_gate", "sclk_uart2", 3, 5),
	GATE(PCLK_UART3, "pclk_uart3", "pclk_bus_root", 3, 6),
	GATE(0, "sclk_uart3_gate", "sclk_uart3", 3, 7),
	GATE(PCLK_UART4, "pclk_uart4", "pclk_bus_root", 3, 8),
	GATE(0, "sclk_uart4_gate", "sclk_uart4", 3, 9),
	GATE(PCLK_UART5, "pclk_uart5", "pclk_bus_root", 3, 10),
	GATE(0, "sclk_uart5_gate", "sclk_uart5", 3, 11),
	GATE(PCLK_UART6, "pclk_uart6", "pclk_bus_root", 3, 12),
	GATE(0, "sclk_uart6_gate", "sclk_uart6", 3, 13),
	GATE(PCLK_UART7, "pclk_uart7", "pclk_bus_root", 3, 14),
	GATE(0, "sclk_uart7_gate", "sclk_uart7", 3, 15),

	/* CLKGATE_CON18-25: I2C gates */
	GATE(PCLK_I2C0, "pclk_i2c0", "pclk_bus_root", 18, 0),
	GATE(0, "sclk_i2c0", "clk_i2c0_src", 18, 1),
	GATE(PCLK_I2C1, "pclk_i2c1", "pclk_bus_root", 18, 2),
	GATE(0, "sclk_i2c1", "clk_i2c1_src", 18, 3),
	GATE(PCLK_I2C2, "pclk_i2c2", "pclk_bus_root", 18, 4),
	GATE(0, "sclk_i2c2", "clk_i2c2_src", 18, 5),
	GATE(PCLK_I2C3, "pclk_i2c3", "pclk_bus_root", 18, 6),
	GATE(0, "sclk_i2c3", "clk_i2c3_src", 18, 7),
	GATE(PCLK_I2C4, "pclk_i2c4", "pclk_bus_root", 18, 8),
	GATE(0, "sclk_i2c4", "clk_i2c4_src", 18, 9),
	GATE(PCLK_I2C5, "pclk_i2c5", "pclk_bus_root", 18, 10),
	GATE(0, "sclk_i2c5", "clk_i2c5_src", 18, 11),
	GATE(PCLK_I2C6, "pclk_i2c6", "pclk_bus_root", 18, 12),
	GATE(0, "sclk_i2c6", "clk_i2c6_src", 18, 13),
	GATE(PCLK_I2C7, "pclk_i2c7", "pclk_bus_root", 18, 14),
	GATE(0, "sclk_i2c7", "clk_i2c7_src", 18, 15),

	/* CLKGATE_CON26-27: SPI gates */
	GATE(PCLK_SPI0, "pclk_spi0", "pclk_bus_root", 26, 0),
	GATE(0, "sclk_spi0", "clk_spi0_src", 26, 1),
	GATE(PCLK_SPI1, "pclk_spi1", "pclk_bus_root", 26, 2),
	GATE(0, "sclk_spi1", "clk_spi1_src", 26, 3),

	/* CLKGATE_CON28: PWM gates */
	GATE(PCLK_PWM0, "pclk_pwm0", "pclk_bus_root", 28, 0),
	GATE(0, "sclk_pwm0", "clk_pwm0_src", 28, 1),
	GATE(PCLK_PWM1, "pclk_pwm1", "pclk_bus_root", 28, 2),
	GATE(0, "sclk_pwm1", "clk_pwm1_src", 28, 3),

	/* CLKGATE_CON29: Timer gates */
	GATE(PCLK_TIMER, "pclk_timer", "pclk_bus_root", 29, 0),
	GATE(CLK_TIMER0, "clk_timer0", "xin24m", 29, 1),
	GATE(CLK_TIMER1, "clk_timer1", "xin24m", 29, 2),
	GATE(CLK_TIMER2, "clk_timer2", "xin24m", 29, 3),
	GATE(CLK_TIMER3, "clk_timer3", "xin24m", 29, 4),
	GATE(CLK_TIMER4, "clk_timer4", "xin24m", 29, 5),
	GATE(CLK_TIMER5, "clk_timer5", "xin24m", 29, 6),

	/* CLKGATE_CON34-35: GMAC gates */
	GATE(0, "aclk_gmac0", "aclk_bus_root", 34, 0),
	GATE(0, "pclk_gmac0", "pclk_bus_root", 34, 1),
	GATE(0, "clk_mac0_ref", "clk_gmac0_src", 34, 2),
	GATE(0, "aclk_gmac1", "aclk_bus_root", 34, 4),
	GATE(0, "pclk_gmac1", "pclk_bus_root", 34, 5),
	GATE(0, "clk_mac1_ref", "clk_gmac1_src", 34, 6),

	/* CLKGATE_CON35-36: EMMC/SDMMC gates */
	GATE(ACLK_EMMC, "aclk_emmc", "aclk_bus_root", 35, 0),
	GATE(HCLK_EMMC, "hclk_emmc", "hclk_bus_root", 35, 1),
	GATE(0, "cclk_src_emmc_gate", "cclk_src_emmc", 35, 2),
	GATE(BCLK_EMMC, "bclk_emmc", "bclk_emmc_src", 35, 3),
	GATE(0, "aclk_sdmmc0", "aclk_bus_root", 36, 0),
	GATE(HCLK_SDMMC0, "hclk_sdmmc0", "hclk_bus_root", 36, 1),
	GATE(0, "cclk_src_sdmmc0_gate", "cclk_src_sdmmc0", 36, 2),

	/* CLKGATE_CON37: Crypto gates */
	GATE(0, "pclk_crypto", "pclk_bus_root", 37, 0),
	GATE(0, "aclk_crypto", "aclk_bus_root", 37, 1),
	GATE(0, "sclk_core_crypto", "clk_core_crypto_src", 37, 2),
	GATE(0, "sclk_pka_crypto", "clk_pka_crypto_src", 37, 3),

	/* CLKGATE_CON38: SFC gate */
	GATE(0, "aclk_sfc", "aclk_bus_root", 38, 0),
	GATE(0, "sclk_sfc_gate", "sclk_sfc", 38, 1),

	/* CLKGATE_CON39: TSADC/SARADC gates */
	GATE(PCLK_TSADC, "pclk_tsadc", "pclk_bus_root", 39, 0),
	GATE(0, "sclk_tsadc", "clk_tsadc_src", 39, 1),
	GATE(PCLK_SARADC, "pclk_saradc", "pclk_bus_root", 39, 2),
	GATE(0, "sclk_saradc", "clk_saradc_src", 39, 3),

	/* CLKGATE_CON40: VOP gates */
	GATE(ACLK_VOP, "aclk_vop", "aclk_vop_root", 40, 0),
	GATE(0, "hclk_vop", "hclk_bus_root", 40, 1),
	GATE(0, "dclk_vop0_gate", "dclk_vop0", 40, 2),
};

static int
rk3528_cru_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);

	if (ofw_bus_is_compatible(dev, "rockchip,rk3528-cru")) {
		device_set_desc(dev, "Rockchip RK3528 Clock & Reset Unit");
		return (BUS_PROBE_DEFAULT);
	}
	return (ENXIO);
}

static int
rk3528_cru_attach(device_t dev)
{
	struct rk_cru_softc *sc;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->clks = rk3528_clks;
	sc->nclks = nitems(rk3528_clks);
	sc->gates = rk3528_gates;
	sc->ngates = nitems(rk3528_gates);
	sc->reset_offset = CRU_SOFTRST_CON(0);
	sc->reset_num = 47 * 16 - 1;

	return (rk_cru_attach(dev));
}

static device_method_t rk3528_cru_methods[] = {
	DEVMETHOD(device_probe,		rk3528_cru_probe),
	DEVMETHOD(device_attach,	rk3528_cru_attach),
	DEVMETHOD_END
};

DEFINE_CLASS_1(rk3528_cru, rk3528_cru_driver, rk3528_cru_methods,
    sizeof(struct rk_cru_softc), rk_cru_driver);

EARLY_DRIVER_MODULE(rk3528_cru, simplebus, rk3528_cru_driver,
    0, 0, BUS_PASS_BUS + BUS_PASS_ORDER_MIDDLE);
