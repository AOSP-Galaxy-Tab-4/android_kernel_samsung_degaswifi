/*
 * Galcore 5.x CPU compatibility for Degas.
 * Keep legacy Marvell CPU identification local to this driver.
 */

#ifndef __GC_HAL_KERNEL_CPU_COMPAT_H__
#define __GC_HAL_KERNEL_CPU_COMPAT_H__

#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 14, 0)

#include <mach/cputype.h>

/*
 * This compatibility path targets the PXA1088-based
 * Degas platform, not newer Marvell SoCs.
 */
#if !defined(CONFIG_CPU_PXA988)
#error "Galcore 5.x legacy compatibility requires PXA1088"
#endif

#define cpu_is_pxa1908()    (0)
#define cpu_is_pxa1928()    (0)
#define cpu_is_pxa1928_zx() (0)
#define cpu_is_pxa1936()    (0)

#else

#include <linux/cputype.h>

#endif

#endif
