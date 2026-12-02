#ifndef TIMER_LATENCY_H
#define TIMER_LATENCY_H

/*
 * Latency measurement driver based on the Cortex-A9 global timer (64 bit, shared by both cores).
 * The counter runs at CPU_CLK / 2 / (prescaler + 1), 333.33 MHz on a 666.67 MHz Zynq, so 3 ns per tick.
 * The counter is read directly from its registers, this is cheaper than XTime_GetTime.
 */

#include <stdint.h>
#include "xil_io.h"
#include "xparameters.h"

#define GTIMER_BASE 0xF8F00200U
#define GTIMER_CNT_LO (GTIMER_BASE + 0x00U)
#define GTIMER_CNT_HI (GTIMER_BASE + 0x04U)
#define GTIMER_CTRL (GTIMER_BASE + 0x08U)
#define GTIMER_CTRL_ENABLE 0x01U
#define GTIMER_CTRL_PRESCALER_SHIFT 8U
#define GTIMER_CTRL_PRESCALER_MASK 0xFF00U

/* the global timer runs at half the CPU clock, the macro name differs between Vitis versions */
#if defined(XPAR_CPU_CORE_CLOCK_FREQ_HZ)
#define TIMER_LAT_BASE_HZ ((uint64_t)XPAR_CPU_CORE_CLOCK_FREQ_HZ / 2U)
#elif defined(XPAR_CPU_CORTEXA9_CORE_CLOCK_FREQ_HZ)
#define TIMER_LAT_BASE_HZ ((uint64_t)XPAR_CPU_CORTEXA9_CORE_CLOCK_FREQ_HZ / 2U)
#elif defined(XPAR_CPU_CORTEXA9_0_CPU_CLK_FREQ_HZ)
#define TIMER_LAT_BASE_HZ ((uint64_t)XPAR_CPU_CORTEXA9_0_CPU_CLK_FREQ_HZ / 2U)
#elif defined(XPAR_PS7_CORTEXA9_0_CPU_CLK_FREQ_HZ)
#define TIMER_LAT_BASE_HZ ((uint64_t)XPAR_PS7_CORTEXA9_0_CPU_CLK_FREQ_HZ / 2U)
#else
#warning "CPU clock macro not found in xparameters.h, assuming 666.67 MHz"
#define TIMER_LAT_BASE_HZ 333333343ULL
#endif

#define TIMER_LAT_CALIB_RUNS 64U

typedef struct {
    uint64_t t_start;
    uint64_t total;
    uint64_t min;
    uint64_t max;
    uint32_t count;
} lat_stat_t;

/* cost of one timer_lat_now() pair, subtracted from every measurement */
static uint64_t timer_lat_overhead = 0U;

static inline uint64_t timer_lat_now(void)
{
    uint32_t hi;
    uint32_t lo;
    uint32_t hi_check;

    /* the two halves are not latched together, re-read if the low word wrapped in between */
    do {
        hi = Xil_In32(GTIMER_CNT_HI);
        lo = Xil_In32(GTIMER_CNT_LO);
        hi_check = Xil_In32(GTIMER_CNT_HI);
    } while (hi != hi_check);

    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline uint64_t timer_lat_hz(void)
{
    uint32_t ctrl = Xil_In32(GTIMER_CTRL);
    uint32_t prescaler = (ctrl & GTIMER_CTRL_PRESCALER_MASK) >> GTIMER_CTRL_PRESCALER_SHIFT;
    return TIMER_LAT_BASE_HZ / (uint64_t)(prescaler + 1U);
}

static inline double timer_lat_ticks_to_ns(double ticks)
{
    return ticks * 1.0e9 / (double)timer_lat_hz();
}

static inline double timer_lat_ticks_to_ms(double ticks)
{
    return ticks * 1.0e3 / (double)timer_lat_hz();
}

static inline void timer_lat_calibrate(void)
{
    uint64_t best = UINT64_MAX;
    uint32_t i;

    for (i = 0U; i < TIMER_LAT_CALIB_RUNS; i++) {
        uint64_t t0 = timer_lat_now();
        uint64_t t1 = timer_lat_now();
        if ((t1 - t0) < best) {
            best = t1 - t0;
        }
    }
    timer_lat_overhead = best;
}

/* starts the global timer if the BSP did not do it already, keeps it running if it did */
static inline void timer_lat_init(void)
{
    uint32_t ctrl = Xil_In32(GTIMER_CTRL);

    if ((ctrl & GTIMER_CTRL_ENABLE) == 0U) {
        Xil_Out32(GTIMER_CNT_LO, 0U);
        Xil_Out32(GTIMER_CNT_HI, 0U);
        Xil_Out32(GTIMER_CTRL, ctrl | GTIMER_CTRL_ENABLE);
    }
    timer_lat_calibrate();
}

static inline void lat_reset(lat_stat_t *s)
{
    s->t_start = 0U;
    s->total = 0U;
    s->min = UINT64_MAX;
    s->max = 0U;
    s->count = 0U;
}

static inline void lat_begin(lat_stat_t *s)
{
    s->t_start = timer_lat_now();
}

static inline uint64_t lat_end(lat_stat_t *s)
{
    uint64_t t_end = timer_lat_now();
    uint64_t dt = t_end - s->t_start;

    dt = (dt > timer_lat_overhead) ? (dt - timer_lat_overhead) : 0U;
    s->total += dt;
    if (dt < s->min) {
        s->min = dt;
    }
    if (dt > s->max) {
        s->max = dt;
    }
    s->count++;
    return dt;
}

static inline double lat_avg_ticks(const lat_stat_t *s)
{
    return (s->count != 0U) ? ((double)s->total / (double)s->count) : 0.0;
}

#endif