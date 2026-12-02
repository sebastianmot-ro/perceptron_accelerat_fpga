/*
 * Hybrid Delta Rule training: forward pass z = (x0*w0 + x1*w1) + b on the PL (perceptron_axi_top),
 * error and weight update on the ARM. The same training also runs only on the ARM with the same
 * shuffle order, so latency, numeric precision and accuracy can be compared.
 *
 * Lines starting with '@' are parsed by src/scripts/evaluate_metrics.py, save the UART output to a file.
 * dataset_points.h is generated with: python src/scripts/evaluate_metrics.py export
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "xparameters.h"
#include "xil_io.h"
#include "timer_latency.h"
#include "dataset_points.h"

#if defined(XPAR_PERCEPTRON_AXI_TOP_0_S00_AXI_BASEADDR)
#define PERC_BASE XPAR_PERCEPTRON_AXI_TOP_0_S00_AXI_BASEADDR
#elif defined(XPAR_PERCEPTRON_AXI_TOP_0_BASEADDR)
#define PERC_BASE XPAR_PERCEPTRON_AXI_TOP_0_BASEADDR
#else
#define PERC_BASE 0x43C00000U
#endif

/* FCLK_CLK0 set in perceptron_zynq_bd.tcl */
#ifndef PL_CLK_HZ
#define PL_CLK_HZ 100000000U
#endif

/* register map of perceptron_axi_top.vhd */
#define REG_CTRL 0x00U
#define REG_STATUS 0x04U
#define REG_X0 0x08U
#define REG_X1 0x0CU
#define REG_W0 0x10U
#define REG_W1 0x14U
#define REG_B 0x18U
#define REG_Z 0x1CU
#define REG_ACT 0x20U
#define REG_CYCLES 0x24U
#define REG_ID 0x28U

#define CTRL_START 0x01U
#define CTRL_SOFT_RST 0x02U
#define STATUS_DONE 0x01U
#define PERC_ID 0x50455243U

/* same hyperparameters as golden_model_perceptron.py */
#define LEARNING_RATE 0.01f
#define EPOCHS 1000U
#define SHUFFLE_SEED 0x2545F491U

/* how many times the whole dataset is passed for the inference latency measurement */
#define INF_REPEAT 10U
#define PL_POLL_LIMIT 100000U

/* bit i = 1 runs dataset i (test00 .. test06) */
#define RUN_DATASET_MASK 0x7FU

typedef struct {
    float w0;
    float w1;
    float b;
} model_t;

typedef struct {
    uint32_t z_mismatch;
    uint32_t z_max_ulp;
    float z_max_abs_err;
    uint32_t act_mismatch;
    uint32_t correct_arm;
    uint32_t correct_pl;
} eval_t;

/* x0 x1 w0 w1 b z act, same content as src/tb/vectors/test_vectors_inputs.mem */
static const uint32_t selftest_vectors[][7] = {
    {0x3F800000U, 0x40000000U, 0x40000000U, 0x3F800000U, 0x3F800000U, 0x40A00000U, 0x3F800000U},
    {0x3F800000U, 0x40000000U, 0xC0000000U, 0xBF800000U, 0xBF800000U, 0xC0A00000U, 0xBF800000U},
    {0x3F800000U, 0x3F800000U, 0x3FC00000U, 0xBFC00000U, 0x00000000U, 0x00000000U, 0x3F800000U},
    {0x3E800000U, 0x3F400000U, 0x3FC00000U, 0xBF000000U, 0x3E000000U, 0x3E000000U, 0x3F800000U},
    {0x3F400000U, 0x3E800000U, 0x3F800000U, 0xBF000000U, 0xBE800000U, 0x3EC00000U, 0x3F800000U},
    {0xBF000000U, 0x3E800000U, 0x40000000U, 0xBFC00000U, 0xBE800000U, 0xBFD00000U, 0xBF800000U},
    {0x00000000U, 0x00000000U, 0x40600000U, 0xC0200000U, 0xBF400000U, 0xBF400000U, 0xBF800000U},
    {0x80000000U, 0x80000000U, 0x3F800000U, 0x3F800000U, 0x80000000U, 0x80000000U, 0x3F800000U}
};

static uint32_t rng_state;
static uint32_t idx_buf[DATASET_MAX_POINTS];
static uint32_t pl_timeouts;
static volatile float inference_sink;

static inline uint32_t f2u(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline float u2f(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t xorshift32(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

/* fresh Fisher-Yates permutation of 0..n-1 every epoch, like np.random.permutation */
static void shuffle_indices(uint32_t n)
{
    uint32_t i;

    for (i = 0U; i < n; i++) {
        idx_buf[i] = i;
    }
    for (i = n - 1U; (n > 1U) && (i > 0U); i--) {
        uint32_t j = xorshift32() % (i + 1U);
        uint32_t tmp = idx_buf[i];
        idx_buf[i] = idx_buf[j];
        idx_buf[j] = tmp;
    }
}

/* same operation order as fp32_mac_fsm: (x0*w0 + x1*w1) + b */
static inline float arm_forward(float x0, float x1, const model_t *m)
{
    float p0 = x0 * m->w0;
    float p1 = x1 * m->w1;
    float s01 = p0 + p1;
    return s01 + m->b;
}

/* sends one sample to the PL, starts the computation and waits for done */
static inline void pl_run(float x0, float x1, const model_t *m)
{
    uint32_t guard = PL_POLL_LIMIT;

    Xil_Out32(PERC_BASE + REG_X0, f2u(x0));
    Xil_Out32(PERC_BASE + REG_X1, f2u(x1));
    Xil_Out32(PERC_BASE + REG_W0, f2u(m->w0));
    Xil_Out32(PERC_BASE + REG_W1, f2u(m->w1));
    Xil_Out32(PERC_BASE + REG_B, f2u(m->b));
    Xil_Out32(PERC_BASE + REG_CTRL, CTRL_START);

    while ((Xil_In32(PERC_BASE + REG_STATUS) & STATUS_DONE) == 0U) {
        if (--guard == 0U) {
            pl_timeouts++;
            break;
        }
    }
}

/* weighted sum z, used by the Delta Rule during training */
static inline float pl_forward(float x0, float x1, const model_t *m)
{
    pl_run(x0, x1, m);
    return u2f(Xil_In32(PERC_BASE + REG_Z));
}

/* inference: weighted sum and sign activation, both computed in the PL */
static inline float pl_infer(float x0, float x1, const model_t *m)
{
    pl_run(x0, x1, m);
    return u2f(Xil_In32(PERC_BASE + REG_ACT));
}

/* inference on the ARM, same activation as activation_func.vhd (z >= 0 gives +1, -0.0 included) */
static inline float arm_infer(float x0, float x1, const model_t *m)
{
    return (arm_forward(x0, x1, m) >= 0.0f) ? 1.0f : -1.0f;
}

/* Delta Rule, same expression order as the golden model: w = w + (lr * delta) * x */
static inline void delta_update(model_t *m, float x0, float x1, float y, float z)
{
    float g = LEARNING_RATE * (y - z);
    m->w0 = m->w0 + g * x0;
    m->w1 = m->w1 + g * x1;
    m->b = m->b + g;
}

static void train_arm(const dataset_t *ds, model_t *m)
{
    uint32_t e;
    uint32_t k;

    m->w0 = 0.0f;
    m->w1 = 0.0f;
    m->b = 0.0f;
    rng_state = SHUFFLE_SEED;

    for (e = 0U; e < EPOCHS; e++) {
        shuffle_indices(ds->n);
        for (k = 0U; k < ds->n; k++) {
            uint32_t i = idx_buf[k];
            float z = arm_forward(ds->x0[i], ds->x1[i], m);
            delta_update(m, ds->x0[i], ds->x1[i], ds->y[i], z);
        }
    }
}

static void train_hybrid(const dataset_t *ds, model_t *m)
{
    uint32_t e;
    uint32_t k;

    m->w0 = 0.0f;
    m->w1 = 0.0f;
    m->b = 0.0f;
    rng_state = SHUFFLE_SEED;

    for (e = 0U; e < EPOCHS; e++) {
        shuffle_indices(ds->n);
        for (k = 0U; k < ds->n; k++) {
            uint32_t i = idx_buf[k];
            float z = pl_forward(ds->x0[i], ds->x1[i], m);
            delta_update(m, ds->x0[i], ds->x1[i], ds->y[i], z);
        }
    }
}

/* distance in representable floats, -0.0 and +0.0 count as equal */
static uint32_t ulp_distance(float a, float b)
{
    uint32_t ua = f2u(a);
    uint32_t ub = f2u(b);
    int64_t oa = (ua & 0x80000000U) ? -(int64_t)(ua & 0x7FFFFFFFU) : (int64_t)ua;
    int64_t ob = (ub & 0x80000000U) ? -(int64_t)(ub & 0x7FFFFFFFU) : (int64_t)ub;
    int64_t d = oa - ob;
    return (uint32_t)((d < 0) ? -d : d);
}

static int pl_check_id(void)
{
    uint32_t id = Xil_In32(PERC_BASE + REG_ID);

    if (id != PERC_ID) {
        printf("perceptron IP not found at 0x%08lx (ID read 0x%08lx)\r\n",
               (unsigned long)PERC_BASE, (unsigned long)id);
        return -1;
    }
    Xil_Out32(PERC_BASE + REG_CTRL, CTRL_SOFT_RST);
    return 0;
}

/* runs the testbench vectors on the PL to check the IP before training */
static uint32_t pl_selftest(void)
{
    uint32_t n = sizeof(selftest_vectors) / sizeof(selftest_vectors[0]);
    uint32_t errors = 0U;
    uint32_t t;

    for (t = 0U; t < n; t++) {
        const uint32_t *v = selftest_vectors[t];
        model_t m = {u2f(v[2]), u2f(v[3]), u2f(v[4])};
        uint32_t z = f2u(pl_forward(u2f(v[0]), u2f(v[1]), &m));
        uint32_t act = Xil_In32(PERC_BASE + REG_ACT);
        int ok = (z == v[5]) && (act == v[6]);

        if (!ok) {
            errors++;
        }
        printf("@SELFTEST,%lu,%s,z=0x%08lx,act=0x%08lx\r\n", (unsigned long)(t + 1U),
               ok ? "PASS" : "FAIL", (unsigned long)z, (unsigned long)act);
    }
    printf("@SELFTEST,summary,%lu,%lu\r\n", (unsigned long)n, (unsigned long)errors);
    return errors;
}

/* average inference latency (weighted sum + activation), ARM measured over the whole batch because it is a few ns */
static void measure_inference(const dataset_t *ds, const model_t *m, lat_stat_t *arm, lat_stat_t *hyb_batch,
                              lat_stat_t *hyb_single)
{
    uint32_t r;
    uint32_t i;
    float acc = 0.0f;

    lat_reset(arm);
    lat_reset(hyb_batch);
    lat_reset(hyb_single);

    lat_begin(arm);
    for (r = 0U; r < INF_REPEAT; r++) {
        for (i = 0U; i < ds->n; i++) {
            acc += arm_infer(ds->x0[i], ds->x1[i], m);
        }
    }
    lat_end(arm);
    inference_sink = acc;

    lat_begin(hyb_batch);
    for (r = 0U; r < INF_REPEAT; r++) {
        for (i = 0U; i < ds->n; i++) {
            acc += pl_infer(ds->x0[i], ds->x1[i], m);
        }
    }
    lat_end(hyb_batch);
    inference_sink = acc;

    for (i = 0U; i < ds->n; i++) {
        lat_begin(hyb_single);
        acc += pl_infer(ds->x0[i], ds->x1[i], m);
        lat_end(hyb_single);
    }
    inference_sink = acc;
}

/* precision: z from PL vs ARM with the same weights, accuracy: sign(z) vs label */
static void evaluate(const dataset_t *ds, const model_t *m_arm, const model_t *m_hyb, eval_t *ev)
{
    uint32_t i;

    memset(ev, 0, sizeof(*ev));
    for (i = 0U; i < ds->n; i++) {
        float x0 = ds->x0[i];
        float x1 = ds->x1[i];
        float z_ref = arm_forward(x0, x1, m_hyb);
        float z_pl = pl_forward(x0, x1, m_hyb);
        float act_pl = u2f(Xil_In32(PERC_BASE + REG_ACT));
        float z_arm = arm_forward(x0, x1, m_arm);
        float pred_arm = (z_arm >= 0.0f) ? 1.0f : -1.0f;
        float err = (z_pl > z_ref) ? (z_pl - z_ref) : (z_ref - z_pl);
        uint32_t ulp = ulp_distance(z_pl, z_ref);

        if (f2u(z_pl) != f2u(z_ref)) {
            ev->z_mismatch++;
        }
        if (err > ev->z_max_abs_err) {
            ev->z_max_abs_err = err;
        }
        if (ulp > ev->z_max_ulp) {
            ev->z_max_ulp = ulp;
        }
        if (act_pl != ((z_pl >= 0.0f) ? 1.0f : -1.0f)) {
            ev->act_mismatch++;
        }
        if (pred_arm == ds->y[i]) {
            ev->correct_arm++;
        }
        if (act_pl == ds->y[i]) {
            ev->correct_pl++;
        }
    }
}

static void print_model(const char *name, const char *tag, const model_t *m)
{
    printf("@RES,%s,w0_%s,0x%08lx\r\n", name, tag, (unsigned long)f2u(m->w0));
    printf("@RES,%s,w1_%s,0x%08lx\r\n", name, tag, (unsigned long)f2u(m->w1));
    printf("@RES,%s,b_%s,0x%08lx\r\n", name, tag, (unsigned long)f2u(m->b));
}

static void run_dataset(const dataset_t *ds)
{
    model_t m_arm;
    model_t m_hyb;
    lat_stat_t t_inf_arm;
    lat_stat_t t_inf_hyb;
    lat_stat_t t_inf_hyb_single;
    eval_t ev;
    double n_inf = (double)ds->n * (double)INF_REPEAT;
    uint32_t pl_cycles;

    pl_timeouts = 0U;
    printf("\r\n%s: %lu points, %lu epochs\r\n", ds->name, (unsigned long)ds->n, (unsigned long)EPOCHS);

    train_arm(ds, &m_arm);
    train_hybrid(ds, &m_hyb);

    measure_inference(ds, &m_hyb, &t_inf_arm, &t_inf_hyb, &t_inf_hyb_single);
    pl_cycles = Xil_In32(PERC_BASE + REG_CYCLES);
    evaluate(ds, &m_arm, &m_hyb, &ev);

    printf("  inference ARM %.1f ns, ARM+FPGA %.1f ns (PL core %lu cycles)\r\n",
           timer_lat_ticks_to_ns((double)t_inf_arm.total / n_inf),
           timer_lat_ticks_to_ns((double)t_inf_hyb.total / n_inf), (unsigned long)pl_cycles);
    printf("  accuracy ARM %lu/%lu, ARM+FPGA %lu/%lu, z mismatches %lu (max %lu ulp)\r\n",
           (unsigned long)ev.correct_arm, (unsigned long)ds->n, (unsigned long)ev.correct_pl,
           (unsigned long)ds->n, (unsigned long)ev.z_mismatch, (unsigned long)ev.z_max_ulp);

    printf("@RES,%s,n_points,%lu\r\n", ds->name, (unsigned long)ds->n);
    printf("@RES,%s,arm_inf_ticks,%.4f\r\n", ds->name, (double)t_inf_arm.total / n_inf);
    printf("@RES,%s,hyb_inf_ticks,%.4f\r\n", ds->name, (double)t_inf_hyb.total / n_inf);
    printf("@RES,%s,hyb_inf_single_avg_ticks,%.4f\r\n", ds->name, lat_avg_ticks(&t_inf_hyb_single));
    printf("@RES,%s,hyb_inf_single_min_ticks,%llu\r\n", ds->name, (unsigned long long)t_inf_hyb_single.min);
    printf("@RES,%s,hyb_inf_single_max_ticks,%llu\r\n", ds->name, (unsigned long long)t_inf_hyb_single.max);
    printf("@RES,%s,pl_cycles,%lu\r\n", ds->name, (unsigned long)pl_cycles);
    print_model(ds->name, "arm", &m_arm);
    print_model(ds->name, "hyb", &m_hyb);
    printf("@RES,%s,correct_arm,%lu\r\n", ds->name, (unsigned long)ev.correct_arm);
    printf("@RES,%s,correct_hyb,%lu\r\n", ds->name, (unsigned long)ev.correct_pl);
    printf("@RES,%s,z_mismatch,%lu\r\n", ds->name, (unsigned long)ev.z_mismatch);
    printf("@RES,%s,z_max_abs_err,%.9g\r\n", ds->name, (double)ev.z_max_abs_err);
    printf("@RES,%s,z_max_ulp,%lu\r\n", ds->name, (unsigned long)ev.z_max_ulp);
    printf("@RES,%s,act_mismatch,%lu\r\n", ds->name, (unsigned long)ev.act_mismatch);
    printf("@RES,%s,pl_timeouts,%lu\r\n", ds->name, (unsigned long)pl_timeouts);
}

int main(void)
{
    uint32_t d;

    printf("\r\nPerceptron hybrid training ARM vs ARM+FPGA\r\n");

    timer_lat_init();
    if (pl_check_id() != 0) {
        return -1;
    }

    printf("@CFG,epochs,%lu\r\n", (unsigned long)EPOCHS);
    printf("@CFG,learning_rate,%.9g\r\n", (double)LEARNING_RATE);
    printf("@CFG,seed,0x%08lx\r\n", (unsigned long)SHUFFLE_SEED);
    printf("@CFG,inf_repeat,%lu\r\n", (unsigned long)INF_REPEAT);
    printf("@CFG,timer_hz,%llu\r\n", (unsigned long long)timer_lat_hz());
    printf("@CFG,timer_overhead_ticks,%llu\r\n", (unsigned long long)timer_lat_overhead);
    printf("@CFG,pl_clk_hz,%lu\r\n", (unsigned long)PL_CLK_HZ);

    if (pl_selftest() != 0U) {
        printf("self-test failed, check the IP and the floating point cores\r\n");
        return -1;
    }

    for (d = 0U; d < DATASET_COUNT; d++) {
        if ((RUN_DATASET_MASK & (1U << d)) != 0U) {
            run_dataset(&datasets[d]);
        }
    }

    printf("@END\r\n");
    return 0;
}