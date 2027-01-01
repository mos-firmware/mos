/* Wi-Fi vs EPD interrupt diagnostics and containment experiment (470 only).
 *
 * Compiled only when a build option asks for it (docs/WIFI-DISPLAY-MEMORY.md):
 *
 *   MOS_EPD_IRQ_DIAG     Log the interrupt layout (esp_intr_dump, the interrupt
 *                        matrix routes of both cores and the CLIC priority and
 *                        enable state of every CPU line), the CPU clock, and one
 *                        summary line per mos_epd_flush() with the stream-fault
 *                        count and the worst DMA EOF gap seen during the flush.
 *   MOS_EPD_IRQ_CONTAIN  Experiment: for the duration of each refresh, route the
 *                        Wi-Fi modem interrupt sources (MAC, PWR, BB, COEX) to
 *                        the allocator's disabled line, then restore them.
 *
 * Why masking and not priority or core pinning: the vendor LCD driver already
 * pins the LCD and GDMA interrupts to core 1 (lcd_driver.c, irq_core =
 * portNUM_PROCESSORS - 1) while the Wi-Fi task is pinned to core 0, and the
 * GDMA EOF handler already runs at level 3, the highest level gdma accepts
 * (LOWMED) and the highest level a FreeRTOS-calling ISR may use (critical
 * sections mask up to RVHAL_EXCM_LEVEL - 1 = 3 on CLIC). Neither knob can move
 * further without editing vendor/, and neither would beat a critical section.
 * Masking the modem sources is the one change mOS owns that removes Wi-Fi
 * interrupt work from the refresh window entirely; the radio is not joined or
 * scanned during a refresh anyway (services/net, panel-gated). Level-triggered
 * sources stay pending and are serviced as soon as the route is restored.
 *
 * With both options OFF this file is not compiled (see CMakeLists.txt). */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <esp_intr_alloc.h>
#include <esp_ipc.h>
#include <esp_log.h>
#include <esp_private/esp_clk.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <riscv/interrupt.h>
#include <soc/clic_reg.h>
#include <soc/interrupt_core0_reg.h>
#include <soc/interrupt_core1_reg.h>
#include <soc/interrupts.h>
#include <soc/reg_base.h>
#include <soc/rtc.h>
#include <soc/soc.h>
#include <soc/soc_caps.h>

#include "boards/common/display/epdiy/output_lcd/lcd_driver.h"
#include "mos_hal_internal.h"

#define TAG "mos.epdirq"

/* Interrupt matrix: one 32-bit map register per source, 4-byte stride, CLIC
 * index in bits [5:0]. On CLIC the register holds the CPU interrupt number plus
 * CLIC_EXT_INTR_NUM_OFFSET (16): the ROM router adds it (seen in esp-emu: the
 * allocator's CPU line 0 for MSPI_PSRAM reads back as 16). 0 = never routed;
 * CPU line 6 is the allocator's INT_MUX_DISABLED_INTNO. */
#define IRQ_MAP_LINE_MASK 0x3Fu
#define IRQ_MAP_OFFSET ((uint32_t)CLIC_EXT_INTR_NUM_OFFSET)
#define IRQ_LINE_DISABLED 6u
#define IRQ_NCORES SOC_CPU_CORES_NUM

_Static_assert(INTERRUPT_CORE0_LCD_CAM_INTR_MAP_REG
                   == DR_REG_INTERRUPT_CORE0_BASE + 4u * (uint32_t)ETS_LCD_CAM_INTR_SOURCE,
               "interrupt matrix stride");
_Static_assert(INTERRUPT_CORE1_MODEM_WIFI_MAC_INTR_MAP_REG
                   == DR_REG_INTERRUPT_CORE1_BASE + 4u * (uint32_t)ETS_MODEM_WIFI_MAC_INTR_SOURCE,
               "interrupt matrix stride (core 1)");

static inline uint32_t map_reg(int core, int source) {
    const uint32_t base = core == 0 ? DR_REG_INTERRUPT_CORE0_BASE : DR_REG_INTERRUPT_CORE1_BASE;
    return base + 4u * (uint32_t)source;
}

/* Raw map field (CLIC index) of a source on a core. */
static inline uint32_t map_field(int core, int source) {
    return REG_READ(map_reg(core, source)) & IRQ_MAP_LINE_MASK;
}

/* True when the map field routes to a live CPU line. */
static inline bool field_routed(uint32_t field) {
    return field >= IRQ_MAP_OFFSET && field - IRQ_MAP_OFFSET != IRQ_LINE_DISABLED;
}

/* CPU interrupt number (esp_cpu / esp_intr_dump numbering) of a map field. */
static inline uint32_t field_line(uint32_t field) {
    return field - IRQ_MAP_OFFSET;
}

static const char* source_name(int source) {
    if (source < 0 || source >= ETS_MAX_INTR_SOURCE || esp_isr_names[source] == NULL) {
        return "?";
    }
    return esp_isr_names[source];
}

#if defined(MOS_EPD_IRQ_DIAG) && MOS_EPD_IRQ_DIAG

/* ---------------------------------------------------------------------- */
/* Interrupt layout dump                                                  */
/* ---------------------------------------------------------------------- */

typedef struct {
    uint32_t enabled;
    uint8_t prio[SOC_CPU_INTR_NUM];
    uintptr_t handler[SOC_CPU_INTR_NUM];
} core_snapshot_t;

static core_snapshot_t s_snap[IRQ_NCORES];

/* Runs on the core being sampled (CLIC state is per core). Keep it small:
 * the IPC task stack is short. */
static void snapshot_this_core(void* arg) {
    core_snapshot_t* snap = arg;
    snap->enabled = esp_cpu_intr_get_enabled_mask();
    for (int line = 0; line < SOC_CPU_INTR_NUM; ++line) {
        snap->prio[line] = (uint8_t)esp_cpu_intr_get_priority(line);
        snap->handler[line] = (uintptr_t)intr_handler_get(line);
    }
}

static void log_cpu_clock(const char* when) {
    rtc_cpu_freq_config_t conf = { 0 };
    rtc_clk_cpu_freq_get_config(&conf);
    ESP_LOGW(TAG, "[%s] cpu clk esp_clk=%d Hz rtc=%" PRIu32 " MHz src=%d src_mhz=%" PRIu32 " caller core=%d",
             when, esp_clk_cpu_freq(), conf.freq_mhz, (int)conf.source, conf.source_freq_mhz, xPortGetCoreID());
}

/* Allocation callbacks may run on either CPU. Keep logging and heap queries
 * outside the callback and retain the first missed request between samples.
 * A failed allocation can be followed by a successful fallback. */
static portMUX_TYPE s_heap_mux = portMUX_INITIALIZER_UNLOCKED;
static unsigned s_misses;
static size_t s_first_bytes;
static uint32_t s_first_caps;

static void IRAM_ATTR alloc_missed(size_t bytes, uint32_t caps, const char* fn) {
    (void)fn;
    portENTER_CRITICAL_SAFE(&s_heap_mux);
    if (s_misses++ == 0) {
        s_first_bytes = bytes;
        s_first_caps = caps;
    }
    portEXIT_CRITICAL_SAFE(&s_heap_mux);
}

static void log_memory(const char* when) {
    portENTER_CRITICAL(&s_heap_mux);
    const unsigned misses = s_misses;
    const size_t bytes = s_first_bytes;
    const uint32_t caps = s_first_caps;
    s_misses = 0;
    portEXIT_CRITICAL(&s_heap_mux);
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "[%s] heap internal=%zu largest=%zu min=%zu psram=%zu misses=%u first=%zu caps=0x%" PRIx32,
             when, heap_caps_get_free_size(internal), heap_caps_get_largest_free_block(internal),
             heap_caps_get_minimum_free_size(internal), heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             misses, misses ? bytes : 0, misses ? caps : 0);
}

void mos_hal_irq_diag_dump(const char* when) {
    static bool registered;
    if (!registered) {
        registered = heap_caps_register_failed_alloc_callback(alloc_missed) == ESP_OK;
        if (!registered) ESP_LOGW(TAG, "allocation diagnostics unavailable");
    }
    log_memory(when);
    log_cpu_clock(when);
    for (int core = 0; core < IRQ_NCORES; ++core) {
        memset(&s_snap[core], 0, sizeof(s_snap[core]));
        if (esp_ipc_call_blocking((uint32_t)core, snapshot_this_core, &s_snap[core]) != ESP_OK) {
            ESP_LOGE(TAG, "[%s] ipc snapshot core %d failed", when, core);
        }
    }

    ESP_LOGW(TAG, "[%s] ---- esp_intr_dump begin ----", when);
    fflush(stdout);
    esp_intr_dump(stdout);
    fflush(stdout);
    ESP_LOGW(TAG, "[%s] ---- esp_intr_dump end ----", when);

    /* Every routed source on both cores, with the line's CLIC state. The Wi-Fi
     * modem sources are routed by the blob directly (esp_rom_route_intr_matrix),
     * so esp_intr_dump only shows their line as reserved: this table is where
     * their core and priority show up. */
    for (int source = 0; source < ETS_MAX_INTR_SOURCE; ++source) {
        for (int core = 0; core < IRQ_NCORES; ++core) {
            const uint32_t field = map_field(core, source);
            if (!field_routed(field)) {
                continue;
            }
            const uint32_t line = field_line(field);
            const bool valid = line < SOC_CPU_INTR_NUM;
            ESP_LOGW(TAG, "[%s] route src=%d %s -> core%d line=%" PRIu32 " prio=%d en=%d handler=0x%08x", when,
                     source, source_name(source), core, line, valid ? s_snap[core].prio[line] : -1,
                     valid ? (int)((s_snap[core].enabled >> line) & 1u) : -1,
                     valid ? (unsigned)s_snap[core].handler[line] : 0u);
        }
    }
    /* The sources this investigation is about, routed or not (raw map field:
     * 0 = never routed, 22 = disabled, else CPU line + 16). */
    static const int key_sources[] = {
        ETS_LCD_CAM_INTR_SOURCE,        ETS_MODEM_WIFI_MAC_INTR_SOURCE, ETS_MODEM_WIFI_PWR_INTR_SOURCE,
        ETS_MODEM_WIFI_BB_INTR_SOURCE,  ETS_MODEM_COEX_INTR_SOURCE,
    };
    for (size_t i = 0; i < sizeof(key_sources) / sizeof(key_sources[0]); ++i) {
        ESP_LOGW(TAG, "[%s] key src=%d %s map core0=%" PRIu32 " core1=%" PRIu32, when, key_sources[i],
                 source_name(key_sources[i]), map_field(0, key_sources[i]), map_field(1, key_sources[i]));
    }
    for (int core = 0; core < IRQ_NCORES; ++core) {
        char buf[SOC_CPU_INTR_NUM * 6 + 1];
        size_t n = 0;
        for (int line = 0; line < SOC_CPU_INTR_NUM && n + 7 < sizeof(buf); ++line) {
            if ((s_snap[core].enabled >> line) & 1u) {
                n += (size_t)snprintf(buf + n, sizeof(buf) - n, " %d:%d", line, s_snap[core].prio[line]);
            }
        }
        buf[n] = '\0';
        ESP_LOGW(TAG, "[%s] core%d enabled lines (line:prio):%s", when, core, buf);
    }
}

/* ---------------------------------------------------------------------- */
/* Per-flush sampling                                                     */
/* ---------------------------------------------------------------------- */

/* A 5 ms esp_timer samples the LCD driver's per-phase EOF statistics (they
 * reset at every phase start) and the CPU clock while the refresh runs. */
#define SAMPLE_PERIOD_US 5000

static esp_timer_handle_t s_sampler;
static volatile int s_gap_max;
static volatile int s_work_max;
static volatile int s_freq_min;
static volatile int s_freq_max;
static volatile uint32_t s_samples;
static int s_freq_before;
static int64_t s_t0;
static uint32_t s_flushes;
static uint32_t s_faults;
static uint32_t s_failures;
static bool s_dumped_fault;

static void sample_cb(void* arg) {
    (void)arg;
    int gap = 0, work = 0;
    epd_lcd_get_stream_stats(&gap, &work);
    if (gap > s_gap_max) s_gap_max = gap;
    if (work > s_work_max) s_work_max = work;
    const int f = esp_clk_cpu_freq();
    if (f < s_freq_min) s_freq_min = f;
    if (f > s_freq_max) s_freq_max = f;
    s_samples++;
}

/* Before panel power-on: the first flush dumps the layout with Wi-Fi up. */
void mos_hal_irq_diag_flush_pre(void) {
    if (s_flushes == 0) {
        mos_hal_irq_diag_dump("before first flush");
    }
}

/* Immediately before the waveform starts streaming. */
void mos_hal_irq_diag_flush_begin(void) {
    if (s_sampler == NULL) {
        const esp_timer_create_args_t args = {
            .callback = sample_cb,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "epdirq",
        };
        if (esp_timer_create(&args, &s_sampler) != ESP_OK) {
            s_sampler = NULL;
        }
    }
    s_gap_max = 0;
    s_work_max = 0;
    s_freq_min = INT32_MAX;
    s_freq_max = 0;
    s_samples = 0;
    s_freq_before = esp_clk_cpu_freq();
    s_t0 = esp_timer_get_time();
    if (s_sampler != NULL) {
        esp_timer_start_periodic(s_sampler, SAMPLE_PERIOD_US);
    }
}

/* Immediately after the waveform returns (before panel power-off). */
void mos_hal_irq_diag_flush_stop(void) {
    if (s_sampler != NULL) {
        esp_timer_stop(s_sampler);
    }
}

/* After panel power-off: one summary line, and layout dumps after the first
 * flush and after the first stream fault. */
void mos_hal_irq_diag_flush_end(int mode, int rc, int masked) {
    /* Last phase's stats: on a fault this is the faulted phase. */
    int last_gap = 0, last_work = 0;
    epd_lcd_get_stream_stats(&last_gap, &last_work);
    const bool fault4 = epd_lcd_scan_failed();
    const int freq_after = esp_clk_cpu_freq();
    s_flushes++;
    if (fault4) s_faults++;
    if (rc != 0) s_failures++;
    const int gap_max = last_gap > s_gap_max ? last_gap : s_gap_max;
    const int work_max = last_work > s_work_max ? last_work : s_work_max;
    ESP_LOGW(TAG,
             "flush#%" PRIu32 " mode=%d rc=%d stream_fault=%d faults=%" PRIu32 "/%" PRIu32 " failed=%" PRIu32
             " eof_gap_max=%dus eof_work_max=%dus last_gap=%dus samples=%" PRIu32
             " cpu_hz before=%d during=%d..%d after=%d wifi_masked=%d %lld ms",
             s_flushes, mode, rc, fault4 ? 1 : 0, s_faults, s_flushes, s_failures, gap_max, work_max, last_gap,
             s_samples, s_freq_before, s_samples ? s_freq_min : 0, s_freq_max, freq_after, masked,
             (long long)((esp_timer_get_time() - s_t0) / 1000));
    if (s_flushes != 1) log_memory("after flush");
    if (s_flushes == 1) {
        mos_hal_irq_diag_dump("after first flush");
    } else if (fault4 && !s_dumped_fault) {
        s_dumped_fault = true;
        mos_hal_irq_diag_dump("after first stream fault");
    }
}

#endif /* MOS_EPD_IRQ_DIAG */

#if defined(MOS_EPD_IRQ_CONTAIN) && MOS_EPD_IRQ_CONTAIN

/* ---------------------------------------------------------------------- */
/* Containment: mask Wi-Fi modem sources during a refresh                 */
/* ---------------------------------------------------------------------- */

static const int s_wifi_sources[] = {
    ETS_MODEM_WIFI_MAC_INTR_SOURCE,
    ETS_MODEM_WIFI_PWR_INTR_SOURCE,
    ETS_MODEM_WIFI_BB_INTR_SOURCE,
    ETS_MODEM_COEX_INTR_SOURCE,
};
#define WIFI_SOURCE_COUNT (sizeof(s_wifi_sources) / sizeof(s_wifi_sources[0]))

static uint32_t s_saved[IRQ_NCORES][WIFI_SOURCE_COUNT];
static bool s_masked[IRQ_NCORES][WIFI_SOURCE_COUNT];
static portMUX_TYPE s_mask_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_logged_mask;

int mos_hal_irq_contain_begin(void) {
    int count = 0;
    portENTER_CRITICAL(&s_mask_mux);
    for (int core = 0; core < IRQ_NCORES; ++core) {
        for (size_t i = 0; i < WIFI_SOURCE_COUNT; ++i) {
            const uint32_t reg = map_reg(core, s_wifi_sources[i]);
            const uint32_t value = REG_READ(reg);
            s_masked[core][i] = field_routed(value & IRQ_MAP_LINE_MASK);
            if (s_masked[core][i]) {
                s_saved[core][i] = value;
                REG_WRITE(reg, (value & ~IRQ_MAP_LINE_MASK) | (IRQ_LINE_DISABLED + IRQ_MAP_OFFSET));
                ++count;
            }
        }
    }
    portEXIT_CRITICAL(&s_mask_mux);
    if (!s_logged_mask) {
        s_logged_mask = true;
        for (int core = 0; core < IRQ_NCORES; ++core) {
            for (size_t i = 0; i < WIFI_SOURCE_COUNT; ++i) {
                if (s_masked[core][i]) {
                    ESP_LOGW(TAG, "contain: masking src=%d %s core%d line=%" PRIu32 " during refresh",
                             s_wifi_sources[i], source_name(s_wifi_sources[i]), core,
                             field_line(s_saved[core][i] & IRQ_MAP_LINE_MASK));
                }
            }
        }
        ESP_LOGW(TAG, "contain: %d Wi-Fi source route(s) masked per refresh", count);
    }
    return count;
}

void mos_hal_irq_contain_end(void) {
    portENTER_CRITICAL(&s_mask_mux);
    for (int core = 0; core < IRQ_NCORES; ++core) {
        for (size_t i = 0; i < WIFI_SOURCE_COUNT; ++i) {
            if (!s_masked[core][i]) {
                continue;
            }
            const uint32_t reg = map_reg(core, s_wifi_sources[i]);
            /* Restore only our own mask: if the driver re-routed the source
             * meanwhile, its new route wins. */
            if ((REG_READ(reg) & IRQ_MAP_LINE_MASK) == IRQ_LINE_DISABLED + IRQ_MAP_OFFSET) {
                REG_WRITE(reg, s_saved[core][i]);
            }
            s_masked[core][i] = false;
        }
    }
    portEXIT_CRITICAL(&s_mask_mux);
}

#endif /* MOS_EPD_IRQ_CONTAIN */
