#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <vulkan/vulkan.h>

static volatile int running = 1;

static void handle_signal(int sig) { (void)sig; running = 0; }

// ── Output buffer (flicker-free rendering) ───────────────────────

#define OUTBUF_SIZE (256 * 1024)
static char outbuf[OUTBUF_SIZE];
static int outpos;

__attribute__((format(printf, 1, 2)))
static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(outbuf + outpos, OUTBUF_SIZE - outpos, fmt, ap);
    va_end(ap);
    if (n > 0) outpos += n;
}

static void out_flush(void) {
    fwrite(outbuf, 1, outpos, stdout);
    fflush(stdout);
    outpos = 0;
}

// ── History ring buffer for graphs ───────────────────────────────

#define HISTORY_MAX 512

typedef struct {
    double values[HISTORY_MAX];
    int head;
    int count;
} History;

static void history_init(History *h) {
    memset(h, 0, sizeof(*h));
}

static void history_push(History *h, double val) {
    h->values[h->head] = val;
    h->head = (h->head + 1) % HISTORY_MAX;
    if (h->count < HISTORY_MAX) h->count++;
}

static double history_get(History *h, int ago) {
    if (ago >= h->count) return 0.0;
    int idx = (h->head - 1 - ago + HISTORY_MAX) % HISTORY_MAX;
    return h->values[idx];
}

// ── Braille graph drawing (nvtop-style) ──────────────────────────

static void out_braille_graph(int width, int height_rows, History *h,
                              const char *color, double manual_max,
                              const char *margin) {
    int dots_high = height_rows * 4;
    int data_points = width * 2;

    double max_val = manual_max;

    // Auto-scale if no manual max
    if (manual_max <= 0) {
        max_val = 0;
        for (int i = 0; i < data_points && i < h->count; i++) {
            double v = history_get(h, i);
            if (v > max_val) max_val = v;
        }
        if (max_val <= 0) max_val = 1.0;
        max_val *= 1.1;
    }

    for (int row = 0; row < height_rows; row++) {
        out("%s%s", margin, color);
        for (int col = 0; col < width; col++) {
            unsigned char braille = 0;

            for (int subcol = 0; subcol < 2; subcol++) {
                int data_idx = (width - 1 - col) * 2 + (1 - subcol);
                double val = (data_idx < h->count) ? history_get(h, data_idx) : 0.0;
                double frac = val / max_val;
                if (frac < 0) frac = 0;
                if (frac > 1) frac = 1;

                int fill_dots = (int)(frac * dots_high + 0.5);
                int row_bottom = (height_rows - 1 - row) * 4;

                static const unsigned char left_bits[]  = {0x40, 0x04, 0x02, 0x01};
                static const unsigned char right_bits[] = {0x80, 0x20, 0x10, 0x08};

                for (int dot = 0; dot < 4; dot++) {
                    if (row_bottom + dot < fill_dots) {
                        if (subcol == 0)
                            braille |= left_bits[dot];
                        else
                            braille |= right_bits[dot];
                    }
                }
            }

            // UTF-8 encode U+2800..U+28FF (always 3 bytes: E2 xx xx)
            unsigned int cp = 0x2800 + braille;
            char utf8[4];
            utf8[0] = 0xE0 | (cp >> 12);
            utf8[1] = 0x80 | ((cp >> 6) & 0x3F);
            utf8[2] = 0x80 | (cp & 0x3F);
            utf8[3] = 0;
            out("%s", utf8);
        }
        out("\033[0m\033[K\n");
    }
}

// ── Vulkan setup ──────────────────────────────────────────────────

typedef struct {
    VkInstance instance;
    VkPhysicalDevice device;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceDriverProperties driver_props;
    VkPhysicalDeviceMemoryProperties mem_props;
    int is_unified;
} GpuContext;

static int gpu_init(GpuContext *ctx) {
    memset(ctx, 0, sizeof(*ctx));

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vktop",
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo create_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
    };
    if (vkCreateInstance(&create_info, NULL, &ctx->instance) != VK_SUCCESS) {
        fprintf(stderr, "Failed to create Vulkan instance\n");
        return -1;
    }

    uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(ctx->instance, &dev_count, NULL);
    if (dev_count == 0) {
        fprintf(stderr, "No Vulkan devices found\n");
        return -1;
    }

    VkPhysicalDevice *devices = calloc(dev_count, sizeof(VkPhysicalDevice));
    vkEnumeratePhysicalDevices(ctx->instance, &dev_count, devices);

    ctx->device = devices[0];
    for (uint32_t i = 0; i < dev_count; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            ctx->device = devices[i];
            break;
        }
    }
    free(devices);

    vkGetPhysicalDeviceProperties(ctx->device, &ctx->props);

    ctx->driver_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 props2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &ctx->driver_props,
    };
    vkGetPhysicalDeviceProperties2(ctx->device, &props2);

    vkGetPhysicalDeviceMemoryProperties(ctx->device, &ctx->mem_props);

    ctx->is_unified = (ctx->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);

    return 0;
}

static void gpu_destroy(GpuContext *ctx) {
    if (ctx->instance) vkDestroyInstance(ctx->instance, NULL);
}

// ── Memory query ──────────────────────────────────────────────────

typedef struct {
    VkDeviceSize heap_size;
    VkDeviceSize heap_budget;
    VkDeviceSize heap_usage;
} HeapInfo;

static void gpu_get_memory(GpuContext *ctx, HeapInfo *heaps, uint32_t *heap_count) {
    *heap_count = ctx->mem_props.memoryHeapCount;

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT,
    };
    VkPhysicalDeviceMemoryProperties2 mem2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
        .pNext = &budget,
    };
    vkGetPhysicalDeviceMemoryProperties2(ctx->device, &mem2);

    for (uint32_t i = 0; i < *heap_count; i++) {
        heaps[i].heap_size = ctx->mem_props.memoryHeaps[i].size;
        heaps[i].heap_budget = budget.heapBudget[i];
        heaps[i].heap_usage = budget.heapUsage[i];
    }
}

// ── DRM fdinfo memory scanning ───────────────────────────────────

static uint64_t scan_drm_fdinfo_memory(void) {
    uint64_t total = 0;
    DIR *proc = opendir("/proc");
    if (!proc) return 0;

    struct dirent *pent;
    while ((pent = readdir(proc))) {
        if (pent->d_name[0] < '0' || pent->d_name[0] > '9') continue;

        char fddir[256];
        snprintf(fddir, sizeof(fddir), "/proc/%s/fdinfo", pent->d_name);
        DIR *fds = opendir(fddir);
        if (!fds) continue;

        struct dirent *fent;
        while ((fent = readdir(fds))) {
            if (fent->d_name[0] == '.') continue;

            char path[512];
            snprintf(path, sizeof(path), "%s/%s", fddir, fent->d_name);
            FILE *f = fopen(path, "r");
            if (!f) continue;

            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "drm-memory-", 11) == 0 ||
                    strncmp(line, "drm-total-", 10) == 0) {
                    char *val = strchr(line, ':');
                    if (val) {
                        val++;
                        uint64_t v = strtoull(val, NULL, 10);
                        if (strstr(val, "KiB"))
                            total += v * 1024;
                        else if (strstr(val, "MiB"))
                            total += v * 1024 * 1024;
                    }
                }
            }
            fclose(f);
        }
        closedir(fds);
    }
    closedir(proc);
    return total;
}

// ── System memory stats ──────────────────────────────────────────

typedef struct {
    uint64_t mem_total;
    uint64_t mem_available;
    uint64_t mem_used;
} SysMemInfo;

static void read_sys_meminfo(SysMemInfo *info) {
    memset(info, 0, sizeof(*info));
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        uint64_t val;
        if (sscanf(line, "MemTotal: %lu kB", &val) == 1)
            info->mem_total = val * 1024;
        else if (sscanf(line, "MemAvailable: %lu kB", &val) == 1)
            info->mem_available = val * 1024;
    }
    fclose(f);

    info->mem_used = info->mem_total > info->mem_available ?
                     info->mem_total - info->mem_available : 0;
}

// ── Power sensor reading ──────────────────────────────────────────

typedef struct {
    char label[64];
    double watts;
} PowerReading;

static int read_power_sensors(PowerReading *readings, int max_readings) {
    int count = 0;
    char path[256], buf[128];

    for (int hwmon = 0; hwmon < 20 && count < max_readings; hwmon++) {
        for (int idx = 1; idx <= 8 && count < max_readings; idx++) {
            snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/power%d_label", hwmon, idx);
            FILE *f = fopen(path, "r");
            if (!f) continue;
            if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
            fclose(f);
            buf[strcspn(buf, "\n")] = 0;
            snprintf(readings[count].label, sizeof(readings[count].label), "%s", buf);

            snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/power%d_input", hwmon, idx);
            f = fopen(path, "r");
            if (!f) {
                snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/power%d_average", hwmon, idx);
                f = fopen(path, "r");
            }
            if (!f) continue;
            if (fgets(buf, sizeof(buf), f)) {
                readings[count].watts = atof(buf) / 1e6;
            }
            fclose(f);
            count++;
        }
    }
    return count;
}

// ── Temperature reading ───────────────────────────────────────────

typedef struct {
    char label[64];
    double celsius;
} TempReading;

static int read_temp_sensors(TempReading *readings, int max_readings) {
    int count = 0;
    char path[256], buf[128];

    for (int hwmon = 0; hwmon < 20 && count < max_readings; hwmon++) {
        for (int idx = 1; idx <= 16 && count < max_readings; idx++) {
            snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/temp%d_label", hwmon, idx);
            FILE *f = fopen(path, "r");
            if (!f) continue;
            if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
            fclose(f);
            buf[strcspn(buf, "\n")] = 0;
            snprintf(readings[count].label, sizeof(readings[count].label), "%s", buf);

            snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/temp%d_input", hwmon, idx);
            f = fopen(path, "r");
            if (!f) continue;
            if (fgets(buf, sizeof(buf), f)) {
                readings[count].celsius = atof(buf) / 1000.0;
            }
            fclose(f);
            count++;
        }
    }
    return count;
}

// ── Drawing helpers ──────────────────────────────────────────────

static void out_bar(int width, double fraction, const char *color) {
    int filled = (int)(fraction * width);
    if (filled > width) filled = width;
    if (filled < 0) filled = 0;

    out("%s", color);
    for (int i = 0; i < filled; i++) out("█");
    out("\033[0;90m");
    for (int i = filled; i < width; i++) out("░");
    out("\033[0m");
}

static const char *format_bytes(uint64_t bytes, char *buf, size_t bufsz) {
    if (bytes >= (uint64_t)1 << 30)
        snprintf(buf, bufsz, "%.2f GiB", (double)bytes / ((uint64_t)1 << 30));
    else if (bytes >= (uint64_t)1 << 20)
        snprintf(buf, bufsz, "%.1f MiB", (double)bytes / ((uint64_t)1 << 20));
    else if (bytes > 0)
        snprintf(buf, bufsz, "%.0f KiB", (double)bytes / ((uint64_t)1 << 10));
    else
        snprintf(buf, bufsz, "0");
    return buf;
}

static void out_separator(int cols) {
    out("\033[90m");
    for (int i = 0; i < cols; i++) out("─");
    out("\033[0m\033[K\n");
}

// ── Graph histories ──────────────────────────────────────────────

#define MAX_POWER_SENSORS  8
#define MAX_TEMP_SENSORS  16

static History mem_history;
static History power_histories[MAX_POWER_SENSORS];
static History temp_histories[MAX_TEMP_SENSORS];
static int histories_initialized;
static int drm_fdinfo_available = -1; // -1 = unknown, 0 = no, 1 = yes

// ── Main display ──────────────────────────────────────────────────

static void display(GpuContext *ctx) {
    struct winsize ws;
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws);
    int cols = ws.ws_col > 40 ? ws.ws_col : 80;
    int bar_width = cols - 42;
    if (bar_width < 10) bar_width = 10;

    int graph_width = cols - 4;
    if (graph_width < 20) graph_width = 20;
    int graph_height = 2;

    if (!histories_initialized) {
        history_init(&mem_history);
        for (int i = 0; i < MAX_POWER_SENSORS; i++)
            history_init(&power_histories[i]);
        for (int i = 0; i < MAX_TEMP_SENSORS; i++)
            history_init(&temp_histories[i]);
        histories_initialized = 1;
    }

    outpos = 0;

    // Home cursor (no clear — overwrite in place)
    out("\033[H");

    // Header
    out("\033[1;36m vktop\033[0m - Vulkan GPU Monitor");
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32];
    strftime(timebuf, sizeof(timebuf), "%H:%M:%S", t);
    out("%*s\033[K\n", cols - 31, timebuf);

    out_separator(cols);

    // Device info
    uint32_t api_major = VK_API_VERSION_MAJOR(ctx->props.apiVersion);
    uint32_t api_minor = VK_API_VERSION_MINOR(ctx->props.apiVersion);
    uint32_t api_patch = VK_API_VERSION_PATCH(ctx->props.apiVersion);

    const char *dev_type = "Unknown";
    switch (ctx->props.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: dev_type = "Integrated GPU"; break;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   dev_type = "Discrete GPU"; break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    dev_type = "Virtual GPU"; break;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:            dev_type = "CPU (Software)"; break;
        default: break;
    }

    out("\033[1m Device:\033[0m  %s\033[K\n", ctx->props.deviceName);
    out("\033[1m Type:\033[0m    %s  \033[1mDriver:\033[0m %s (%s)  \033[1mVulkan:\033[0m %u.%u.%u\033[K\n",
        dev_type, ctx->driver_props.driverName, ctx->driver_props.driverInfo,
        api_major, api_minor, api_patch);

    out_separator(cols);

    // ── Memory ──
    out("\033[1;33m Memory\033[0m\033[K\n");

    HeapInfo heaps[VK_MAX_MEMORY_HEAPS];
    uint32_t heap_count;
    gpu_get_memory(ctx, heaps, &heap_count);

    // Check DRM fdinfo on first call only (expensive scan)
    if (drm_fdinfo_available < 0) {
        uint64_t drm = scan_drm_fdinfo_memory();
        drm_fdinfo_available = drm > 0 ? 1 : 0;
    }

    SysMemInfo sysmem;
    read_sys_meminfo(&sysmem);

    if (ctx->is_unified) {
        // Unified memory: show system RAM (it's the only accurate metric)
        // GPU and CPU share the same physical memory pool
        double frac = sysmem.mem_total > 0 ?
                      (double)sysmem.mem_used / (double)sysmem.mem_total : 0;

        char used_buf[32], total_buf[32];
        format_bytes(sysmem.mem_used, used_buf, sizeof(used_buf));
        format_bytes(sysmem.mem_total, total_buf, sizeof(total_buf));

        out(" MEM    │ ");
        out_bar(bar_width, frac,
                frac > 0.9 ? "\033[1;31m" : frac > 0.7 ? "\033[1;33m" : "\033[1;32m");
        out(" │ %s / %s (%.1f%%)\033[K\n", used_buf, total_buf, frac * 100.0);

        // Show Vulkan GPU budget as extra info
        for (uint32_t i = 0; i < heap_count; i++) {
            if (!(ctx->mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
                continue;
            if (heaps[i].heap_budget > 0) {
                char bud_buf[32];
                format_bytes(heaps[i].heap_budget, bud_buf, sizeof(bud_buf));
                out("          \033[90mUnified memory │ GPU budget: %s\033[0m\033[K\n", bud_buf);
            }
            break;
        }

        history_push(&mem_history, frac * 100.0);
    } else {
        // Discrete GPU: show VRAM from Vulkan budget
        for (uint32_t i = 0; i < heap_count; i++) {
            VkMemoryHeapFlags flags = ctx->mem_props.memoryHeaps[i].flags;
            if (!(flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;

            VkDeviceSize usage = heaps[i].heap_usage;
            VkDeviceSize total = heaps[i].heap_size;
            VkDeviceSize capacity = heaps[i].heap_budget > 0 ? heaps[i].heap_budget : total;

            // Try DRM fdinfo if Vulkan reports 0
            if (usage == 0 && drm_fdinfo_available == 1)
                usage = scan_drm_fdinfo_memory();

            double frac = capacity > 0 ? (double)usage / (double)capacity : 0;
            if (frac > 1.0) frac = 1.0;

            char used_buf[32], cap_buf[32];
            format_bytes(usage, used_buf, sizeof(used_buf));
            format_bytes(capacity, cap_buf, sizeof(cap_buf));

            out(" VRAM   │ ");
            out_bar(bar_width, frac,
                    frac > 0.9 ? "\033[1;31m" : frac > 0.7 ? "\033[1;33m" : "\033[1;32m");
            out(" │ %s / %s (%.1f%%)\033[K\n", used_buf, cap_buf, frac * 100.0);

            history_push(&mem_history, frac * 100.0);
            break;
        }
    }

    // Memory graph
    out("  \033[90m%.0f%%\033[0m\033[K\n", history_get(&mem_history, 0));
    out_braille_graph(graph_width, graph_height, &mem_history, "\033[33m", 100.0, "  ");

    out_separator(cols);

    // ── Power ──
    PowerReading power[MAX_POWER_SENSORS];
    int power_count = read_power_sensors(power, MAX_POWER_SENSORS);
    if (power_count > 0) {
        out("\033[1;35m Power\033[0m\033[K\n");

        for (int i = 0; i < power_count; i++) {
            history_push(&power_histories[i], power[i].watts);

            const char *pcolor = power[i].watts > 15 ? "\033[1;31m" :
                                 power[i].watts > 8  ? "\033[1;33m" : "\033[1;35m";
            out(" %-20s │ %s%6.2f W\033[0m\033[K\n", power[i].label, pcolor, power[i].watts);
        }

        out("  \033[90m%.1fW\033[0m\033[K\n", history_get(&power_histories[0], 0));
        out_braille_graph(graph_width, graph_height, &power_histories[0], "\033[35m", -1, "  ");

        out_separator(cols);
    }

    // ── Thermals ──
    TempReading temps[MAX_TEMP_SENSORS];
    int temp_count = read_temp_sensors(temps, MAX_TEMP_SENSORS);
    if (temp_count > 0) {
        out("\033[1;31m Thermals\033[0m\033[K\n");

        int gpu_temp_idx = -1;
        for (int i = 0; i < temp_count; i++) {
            history_push(&temp_histories[i], temps[i].celsius);

            const char *tcolor = temps[i].celsius > 85 ? "\033[1;31m" :
                                 temps[i].celsius > 65 ? "\033[1;33m" : "\033[1;32m";
            out(" %-20s │ %s%5.1f °C\033[0m\033[K\n", temps[i].label, tcolor, temps[i].celsius);

            if (gpu_temp_idx < 0 && strcasestr(temps[i].label, "gpu"))
                gpu_temp_idx = i;
        }

        int graph_idx = gpu_temp_idx >= 0 ? gpu_temp_idx : 0;
        out("  \033[90m%.1f°C\033[0m\033[K\n", history_get(&temp_histories[graph_idx], 0));
        out_braille_graph(graph_width, graph_height, &temp_histories[graph_idx], "\033[31m", 110.0, "  ");

        out_separator(cols);
    }

    out("\033[K\n\033[90m Press Ctrl+C to exit │ Refresh: 1s\033[0m\033[K\n");

    // Clear everything below (removes stale lines from previous frames)
    out("\033[J");

    out_flush();
}

int main(void) {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    printf("\033[?25l");  // hide cursor
    printf("\033[2J");     // clear screen once at start
    fflush(stdout);

    GpuContext ctx;
    if (gpu_init(&ctx) != 0) {
        printf("\033[?25h");
        return 1;
    }

    while (running) {
        display(&ctx);
        for (int i = 0; i < 10 && running; i++)
            usleep(100000);
    }

    printf("\033[?25h\033[0m\n");
    gpu_destroy(&ctx);
    return 0;
}
