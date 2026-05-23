/*
 * Copyright 2017 Emmanuel Vadot <manu@freebsd.org>
 * Copyright 2024 RK3528 support added
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *  1. Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *  2. Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/module.h>
#include <sys/queue.h>
#include <sys/taskqueue.h>
#include <sys/malloc.h>
#include <sys/systm.h>

#include <machine/bus.h>

#include <dev/mmc/bridge.h>
#include <dev/mmc/mmc_fdt_helpers.h>
#include <dev/mmc/mmcreg.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <dev/extres/clk/clk.h>

#include <dev/mmc/host/dwmmc_reg.h>
#include <dev/mmc/host/dwmmc_var.h>

#include "opt_mmccam.h"

enum RKTYPE {
	RK2928 = 1,
	RK3288,
	RK3528,
};

static struct ofw_compat_data compat_data[] = {
	{"rockchip,rk2928-dw-mshc",	RK2928},
	{"rockchip,rk3288-dw-mshc",	RK3288},
	{"rockchip,rk3528-dw-mshc",	RK3528},
	{NULL,				0},
};

#define	READ4(_sc, _reg) \
	bus_read_4((_sc)->res[0], _reg)
#define	WRITE4(_sc, _reg, _val) \
	bus_write_4((_sc)->res[0], _reg, _val)

#define	DWMMC_LOCK(_sc)			mtx_lock(&(_sc)->sc_mtx)
#define	DWMMC_UNLOCK(_sc)		mtx_unlock(&(_sc)->sc_mtx)

#define	PSECS_PER_SEC		1000000000000LL
#define	DELAY_ELEMENT_PSEC	60
#define	DIV_ROUND_CLOSEST(x, divisor)	(((x) + (divisor) / 2) / (divisor))

static int dwmmc_rockchip_update_ios(struct dwmmc_softc *sc,
    struct mmc_ios *ios);
static int dwmmc_rockchip_tune(struct dwmmc_softc *sc, uint32_t opcode);
static int dwmmc_rockchip_retune(struct dwmmc_softc *sc);

/* ------------------------------------------------------------------ */
/* Phase control (ported from Linux dw_mmc-rockchip.c)                 */
/* ------------------------------------------------------------------ */

static int
rockchip_mmc_get_phase(struct dwmmc_softc *sc, bool sample)
{
	uint64_t rate;
	uint32_t raw_value;
	uint32_t delay_num;
	int degrees;

	clk_get_freq(sc->ciu, &rate);
	rate /= RK3288_CLKGEN_DIV;

	if (!rate)
		return (0);

	if (sample)
		raw_value = READ4(sc, SDMMC_TIMING_CON1) >> 1;
	else
		raw_value = READ4(sc, SDMMC_TIMING_CON0) >> 1;

	degrees = (raw_value & SDMMC_PHASE_DEGREE_MASK) * 90;

	if (raw_value & SDMMC_PHASE_DELAY_SEL) {
		uint64_t factor = (DELAY_ELEMENT_PSEC / 10) *
		    36 * (rate / 10000);

		delay_num = (raw_value & SDMMC_PHASE_DELAY_NUM_MASK)
		    >> SDMMC_PHASE_DELAY_NUM_SHIFT;
		degrees += DIV_ROUND_CLOSEST(delay_num * factor, 1000000);
	}

	return (degrees % 360);
}

static int
rockchip_mmc_set_phase(struct dwmmc_softc *sc, bool sample, int degrees)
{
	uint64_t rate;
	uint8_t nineties, remainder, delay_num;
	uint32_t raw_value;
	uint64_t delay;

	clk_get_freq(sc->ciu, &rate);
	rate /= RK3288_CLKGEN_DIV;

	if (!rate) {
		device_printf(sc->dev, "%s: invalid clk rate\n", __func__);
		return (EINVAL);
	}

	nineties = degrees / 90;
	remainder = degrees % 90;

	delay = 10000000;	/* PSECS_PER_SEC / 10000 / 10 */
	delay *= remainder;
	delay = DIV_ROUND_CLOSEST(delay,
	    (rate / 1000) * 36 * (DELAY_ELEMENT_PSEC / 10));

	delay_num = (uint8_t)min(delay, 255);

	raw_value = delay_num ? SDMMC_PHASE_DELAY_SEL : 0;
	raw_value |= delay_num << SDMMC_PHASE_DELAY_NUM_SHIFT;
	raw_value |= nineties;

	if (sample)
		WRITE4(sc, SDMMC_TIMING_CON1,
		    SDMMC_HIWORD_UPDATE(raw_value, SDMMC_PHASE_HIWORD_MASK,
		    SDMMC_PHASE_HIWORD_SHIFT));
	else
		WRITE4(sc, SDMMC_TIMING_CON0,
		    SDMMC_HIWORD_UPDATE(raw_value, SDMMC_PHASE_HIWORD_MASK,
		    SDMMC_PHASE_HIWORD_SHIFT));

	return (0);
}

/* ------------------------------------------------------------------ */
/* V2 Tuning (RK3528-specific, 4-phase sweep)                         */
/* ------------------------------------------------------------------ */

static int
dwmmc_rockchip_v2_execute_tuning(struct dwmmc_softc *sc, uint32_t opcode)
{
	uint32_t degrees[4] = {0, 90, 180, 270};
	int degree;
	int i;
	static bool inherit = true;

	if (inherit) {
		inherit = false;
		i = rockchip_mmc_get_phase(sc, true) / 90;
		if (i >= 4)
			i = 0;
		degree = degrees[i];
		goto done;
	}

	for (i = 0; i < 4; i++) {
		degree = degrees[i] + sc->last_degree + 90;
		degree = degree % 360;
		rockchip_mmc_set_phase(sc, true, degree);
		if (dwmmc_send_tuning_cmd(sc, opcode) == 0)
			break;
	}

	if (i == 4) {
		device_printf(sc->dev, "V2 tuning: All phases bad!\n");
		return (EIO);
	}

done:
	device_printf(sc->dev, "Successfully tuned phase to %d\n", degree);
	sc->last_degree = degree;
	return (0);
}

/* ------------------------------------------------------------------ */
/* Full tuning (ported from Linux rk3288_execute_tuning)               */
/* ------------------------------------------------------------------ */

#define	TUNING_ITERATION_TO_PHASE(i, n)	DIV_ROUND_CLOSEST((i) * 360, n)

static int
dwmmc_rockchip_rk3288_execute_tuning(struct dwmmc_softc *sc, uint32_t opcode)
{
	int i;
	bool v, prev_v = false, first_v;
	int range_count = 0;
	int longest_range_len = -1;
	int longest_range = -1;
	int middle_phase, real_middle_phase;
	int ret = 0;

	struct range_t {
		int start;
		int end;
	};
	struct range_t *ranges;
	int num_phases = sc->num_phases;

	ranges = malloc(sizeof(*ranges) * (num_phases / 2 + 1),
	    M_DEVBUF, M_NOWAIT | M_ZERO);
	if (ranges == NULL)
		return (ENOMEM);

	/* Try each phase and extract good ranges */
	for (i = 0; i < num_phases; ) {
		if (TUNING_ITERATION_TO_PHASE(i, num_phases) > 270)
			break;

		rockchip_mmc_set_phase(sc, true,
		    TUNING_ITERATION_TO_PHASE(i, num_phases));

		v = (dwmmc_send_tuning_cmd(sc, opcode) == 0);

		if (i == 0)
			first_v = v;

		if (!prev_v && v) {
			range_count++;
			ranges[range_count - 1].start = i;
		}
		if (v) {
			ranges[range_count - 1].end = i;
			i++;
		} else if (i == num_phases - 1) {
			i++;
		} else {
			i += DIV_ROUND_CLOSEST(20 * num_phases, 360);
			if (i >= num_phases)
				i = num_phases - 1;
		}
		prev_v = v;
	}

	if (range_count == 0) {
		device_printf(sc->dev, "Tuning: All phases bad!\n");
		ret = EIO;
		goto free;
	}

	/* Wrap around case, merge the end points */
	if (range_count > 1 && first_v && v) {
		ranges[0].start = ranges[range_count - 1].start;
		range_count--;
	}

	if (ranges[0].start == 0 && ranges[0].end == num_phases - 1) {
		rockchip_mmc_set_phase(sc, true, sc->default_sample_phase);
		device_printf(sc->dev,
		    "All phases work, using default phase %d.\n",
		    sc->default_sample_phase);
		goto free;
	}

	/* Find the longest range */
	for (i = 0; i < range_count; i++) {
		int len = ranges[i].end - ranges[i].start + 1;

		if (len < 0)
			len += num_phases;

		if (longest_range_len < len) {
			longest_range_len = len;
			longest_range = i;
		}
	}

	middle_phase = ranges[longest_range].start + longest_range_len / 2;
	middle_phase %= num_phases;
	real_middle_phase = TUNING_ITERATION_TO_PHASE(middle_phase, num_phases);

	if (real_middle_phase > 270) {
		if (real_middle_phase < 315)
			real_middle_phase = 270;
		else
			real_middle_phase = 360;
	}

	rockchip_mmc_set_phase(sc, true, real_middle_phase);
	device_printf(sc->dev, "Successfully tuned phase to %d\n",
	    real_middle_phase);
	sc->last_degree = real_middle_phase;

free:
	free(ranges, M_DEVBUF);
	return (ret);
}

/* ------------------------------------------------------------------ */
/* Tuning callback for dwmmc.c                                        */
/* ------------------------------------------------------------------ */

static int
dwmmc_rockchip_tune(struct dwmmc_softc *sc, uint32_t opcode)
{

	if (sc->use_v2_tuning) {
		if (dwmmc_rockchip_v2_execute_tuning(sc, opcode) == 0)
			return (0);
	}

	return (dwmmc_rockchip_rk3288_execute_tuning(sc, opcode));
}

static int
dwmmc_rockchip_retune(struct dwmmc_softc *sc)
{
	uint32_t opcode;
	const struct mmc_ios *ios = &sc->host.ios;

	switch (ios->timing) {
	case bus_timing_mmc_hs200:
		opcode = MMC_SEND_TUNING_BLOCK_HS200;
		break;
	case bus_timing_uhs_sdr50:
	case bus_timing_uhs_sdr104:
		opcode = MMC_SEND_TUNING_BLOCK;
		break;
	default:
		return (0);
	}

	return (dwmmc_rockchip_tune(sc, opcode));
}

/* ------------------------------------------------------------------ */
/* Enhanced set_ios (clock + phase management)                         */
/* ------------------------------------------------------------------ */

static int
dwmmc_rockchip_update_ios(struct dwmmc_softc *sc, struct mmc_ios *ios)
{
	unsigned int cclkin, clock;
	int error;

	if (ios->clock == 0)
		return (0);

	clock = ios->clock;
	sc->bus_hz = clock;

	if (sc->ciu) {
		/*
		 * CIU clock must be at least bus_hz * RK3288_CLKGEN_DIV
		 * because the internal divider halves it again.
		 * For DDR52 8-bit eMMC mode: CIU needs 4x bus_hz.
		 */
		cclkin = clock * RK3288_CLKGEN_DIV;
		if (ios->bus_width == bus_width_8 &&
		    ios->timing == bus_timing_mmc_ddr52)
			cclkin = 2 * clock * RK3288_CLKGEN_DIV;

		error = clk_set_freq(sc->ciu, cclkin, CLK_SET_ROUND_DOWN);
		if (error != 0) {
			device_printf(sc->dev,
			    "failed to set ciu freq to %u: %d\n",
			    cclkin, error);
			return (error);
		}
	}

	/*
	 * Set sample phase for modes that don't require tuning
	 * (modes <= HS). Use internal phase control if USRID matches.
	 */
	if (ios->timing <= bus_timing_hs &&
	    sc->usrid == SDMMC_USRID_INTER_PHASE) {
		rockchip_mmc_set_phase(sc, true,
		    sc->default_sample_phase);
	}

	/* Set drive phase based on timing mode */
	{
		int phase = 90;

		switch (ios->timing) {
		case bus_timing_mmc_ddr52:
			if (ios->bus_width == bus_width_8)
				phase = 180;
			break;
		case bus_timing_uhs_sdr104:
		case bus_timing_mmc_hs200:
			phase = 180;
			break;
		default:
			break;
		}

		if (sc->usrid == SDMMC_USRID_INTER_PHASE)
			rockchip_mmc_set_phase(sc, false, phase);
	}

	return (0);
}

/* ------------------------------------------------------------------ */
/* Probe / Attach                                                     */
/* ------------------------------------------------------------------ */

static int
rockchip_dwmmc_probe(device_t dev)
{

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);

	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Synopsys DesignWare Mobile "
	    "Storage Host Controller (RockChip)");

	return (BUS_PROBE_VENDOR);
}

static int
rockchip_dwmmc_attach(device_t dev)
{
	struct dwmmc_softc *sc;
	int type;
	phandle_t node;
	pcell_t dts_value;
	int error;

	sc = device_get_softc(dev);
	sc->hwtype = HWTYPE_ROCKCHIP;
	type = ofw_bus_search_compatible(dev, compat_data)->ocd_data;

	switch (type) {
	case RK2928:
		sc->use_pio = 1;
		break;
	default:
		break;
	}

	sc->update_ios = &dwmmc_rockchip_update_ios;
	sc->tune = &dwmmc_rockchip_tune;
	sc->retune = &dwmmc_rockchip_retune;

	/* Parse optional phase clocks before dwmmc_attach */
	node = ofw_bus_get_node(dev);
	if (node != -1) {
		/* ciu-drive clock (optional) */
		error = clk_get_by_ofw_name(dev, 0, "ciu-drive",
		    &sc->ciu_drive);
		if (error != 0 && error != ENOENT && error != ENODEV) {
			if (bootverbose)
				device_printf(dev,
				    "Cannot get 'ciu-drive' clock\n");
			sc->ciu_drive = NULL;
		}

		/* ciu-sample clock (optional) */
		error = clk_get_by_ofw_name(dev, 0, "ciu-sample",
		    &sc->ciu_sample);
		if (error != 0 && error != ENOENT && error != ENODEV) {
			if (bootverbose)
				device_printf(dev,
				    "Cannot get 'ciu-sample' clock\n");
			sc->ciu_sample = NULL;
		}

		/* rockchip,use-v2-tuning */
		sc->use_v2_tuning = OF_hasprop(node,
		    "rockchip,use-v2-tuning");

		/* rockchip,default-sample-phase */
		sc->default_sample_phase = 0;
		if (OF_getencprop(node, "rockchip,default-sample-phase",
		    &dts_value, sizeof(dts_value)) > 0)
			sc->default_sample_phase = (int)dts_value;

		sc->num_phases = 360;
		if (OF_getencprop(node, "rockchip,desired-num-phases",
		    &dts_value, sizeof(dts_value)) > 0)
			sc->num_phases = (int)dts_value;
	}

	error = dwmmc_attach(dev);
	if (error != 0)
		return (error);

	/*
	 * After dwmmc_attach, read USRID to determine if we use
	 * internal phase control or external clock phase control.
	 */
	sc->usrid = READ4(sc, SDMMC_USRID);
	if (sc->usrid == SDMMC_USRID_INTER_PHASE) {
		if (bootverbose)
			device_printf(dev,
			    "Using internal phase control (USRID 0x%08x)\n",
			    sc->usrid);
	} else {
		if (bootverbose)
			device_printf(dev,
			    "USRID 0x%08x: using external clk phase\n",
			    sc->usrid);
	}

	/* Set default sample phase after init */
	if (sc->usrid == SDMMC_USRID_INTER_PHASE)
		rockchip_mmc_set_phase(sc, true, sc->default_sample_phase);

	/* Compute bus_hz from CIU / CLKGEN_DIV */
	{
		uint64_t rate;
		clk_get_freq(sc->ciu, &rate);
		sc->bus_hz = rate / RK3288_CLKGEN_DIV;
	}

	return (0);
}

/* ------------------------------------------------------------------ */
/* Device methods                                                     */
/* ------------------------------------------------------------------ */

static device_method_t rockchip_dwmmc_methods[] = {
	/* bus interface */
	DEVMETHOD(device_probe, rockchip_dwmmc_probe),
	DEVMETHOD(device_attach, rockchip_dwmmc_attach),
	DEVMETHOD(device_detach, dwmmc_detach),

	DEVMETHOD_END
};

DEFINE_CLASS_1(rockchip_dwmmc, rockchip_dwmmc_driver, rockchip_dwmmc_methods,
    sizeof(struct dwmmc_softc), dwmmc_driver);

DRIVER_MODULE(rockchip_dwmmc, simplebus, rockchip_dwmmc_driver, 0, 0);
DRIVER_MODULE(rockchip_dwmmc, ofwbus, rockchip_dwmmc_driver, NULL, NULL);
#ifndef MMCCAM
MMC_DECLARE_BRIDGE(rockchip_dwmmc);
#endif
