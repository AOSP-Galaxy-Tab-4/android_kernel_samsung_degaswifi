#ifndef _LINUX_PLATFORM_DATA_GPU4DEV_H
#define _LINUX_PLATFORM_DATA_GPU4DEV_H

/*
 * linux/arch/arm/mach-mmp/include/mach/gpu4dev.h
 *
 *  Copyright (C) 2012 Marvell International Ltd.
 *  All rights reserved.
 *
 *  2014-02-27	Liang Peng <pengl@marvell.com>
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License. See the file COPYING in the main directory of this archive for
 * more details.
 */
#include <linux/notifier.h>

#define GPUFREQ_POSTCHANGE_UP   (0xBEAD)
#define GPUFREQ_POSTCHANGE_DOWN (0xDAEB)

#ifdef CONFIG_DEVFREQ_GOV_THROUGHPUT
#define generate_evoc(gpu, cpu) ((gpu) || (cpu))
int pxa_gpu_ddr_update_demand(unsigned int gpu, unsigned int khz);
int pxa_gpu_ddr_register_notifier(
	struct srcu_notifier_head *chain, unsigned int gpu);
int pxa_gpu_ddr_unregister_notifier(
	struct srcu_notifier_head *chain, unsigned int gpu);
#endif



#define GPUFREQ_GPU_NUMS 3
#define GPUFREQ_PRECHANGE 0
#define GPUFREQ_POSTCHANGE 1

struct gpufreq_freqs {
    unsigned int gpu;
    unsigned int old_freq;
    unsigned int new_freq;

    /* clk value for axi bus*/
    unsigned int axi_old_freq;
    unsigned int axi_new_freq;
};

#endif
