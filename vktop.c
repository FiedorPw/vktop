#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <sys/ioctl.h>
#include <vulkan/vulkan.h>

static volatile int running = 1;

static void handle_signal(int sig) { (void)sig; running = 0; }

// ── Vulkan setup ──────────────────────────────────────────────────

typedef struct {
    VkInstance instance;
    VkPhysicalDevice device;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceDriverProperties driver_props;
    VkPhysicalDeviceMemoryProperties mem_props;
    int has_memory_budget;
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

    // Pick first non-software device, fallback to first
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

    // Get driver info
    ctx->driver_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 props2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &ctx->driver_props,
    };
    vkGetPhysicalDeviceProperties2(ctx->device, &props2);

    vkGetPhysicalDeviceMemoryProperties(ctx->device, &ctx->mem_props);

    // Check for memory budget extension
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(ctx->device, NULL, &ext_count, NULL);
    VkExtensionProperties *exts = calloc(ext_count, sizeof(VkExtensionProperties));
    vkEnumerateDeviceExtensionProperties(ctx->device, NULL, &ext_count, exts);
    for (uint32_t i = 0; i < ext_count; i++) {
        if (strcmp(exts[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {
            ctx->has_memory_budget = 1;
            break;
        }
    }
    free(exts);

    return 0;
}

static void gpu_destroy(GpuContext *ctx) {
    if (ctx->instance) vkDestroyInstance(ctx->instance, NULL);
}

// ── Memory budget query ───────────────────────────────────────────

typedef struct {
    VkDeviceSize heap_size;
    VkDeviceSize heap_budget;
    VkDeviceSize heap_usage;
} HeapInfo;

static void gpu_get_memory(GpuContext *ctx, HeapInfo *heaps, uint32_t *heap_count) {
    *heap_count = ctx->mem_props.memoryHeapCount;

    if (ctx->has_memory_budget) {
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
    } else {
        for (uint32_t i = 0; i < *heap_count; i++) {
            heaps[i].heap_size = ctx->mem_props.memoryHeaps[i].size;
            heaps[i].heap_budget = 0;
            heaps[i].heap_usage = 0;
        }
    }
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
                // Try _average
                snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%d/power%d_average", hwmon, idx);
                f = fopen(path, "r");
            }
            if (!f) continue;
            if (fgets(buf, sizeof(buf), f)) {
                readings[count].watts = atof(buf) / 1e6; // microwatts to watts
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

// ── Bar drawing ───────────────────────────────────────────────────

static void draw_bar(int width, double fraction, const char *color) {
    int filled = (int)(fraction * width);
    if (filled > width) filled = width;
    if (filled < 0) filled = 0;

    printf("%s", color);
    for (int i = 0; i < filled; i++) printf("█");
    printf("\033[0;90m");
    for (int i = filled; i < width; i++) printf("░");
    printf("\033[0m");
}

static const char *format_bytes(VkDeviceSize bytes, char *buf, size_t bufsz) {
    if (bytes >= (VkDeviceSize)1 << 30)
        snprintf(buf, bufsz, "%.2f GiB", (double)bytes / (1 << 30));
    else if (bytes >= (VkDeviceSize)1 << 20)
        snprintf(buf, bufsz, "%.1f MiB", (double)bytes / (1 << 20));
    else
        snprintf(buf, bufsz, "%.0f KiB", (double)bytes / (1 << 10));
    return buf;
}

// ── Main display ──────────────────────────────────────────────────

static void display(GpuContext *ctx) {
    struct winsize ws;
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws);
    int cols = ws.ws_col > 40 ? ws.ws_col : 80;
    int bar_width = cols - 42;
    if (bar_width < 10) bar_width = 10;

    // Clear screen and home
    printf("\033[2J\033[H");

    // Header
    printf("\033[1;36m vktop\033[0m - Vulkan GPU Monitor");
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32];
    strftime(timebuf, sizeof(timebuf), "%H:%M:%S", t);
    printf("%*s\n", cols - 31, timebuf);

    // Separator
    printf("\033[90m");
    for (int i = 0; i < cols; i++) printf("─");
    printf("\033[0m\n");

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

    printf("\033[1m Device:\033[0m  %s\n", ctx->props.deviceName);
    printf("\033[1m Type:\033[0m    %s\n", dev_type);
    printf("\033[1m Driver:\033[0m  %s (%s)\n", ctx->driver_props.driverName, ctx->driver_props.driverInfo);
    printf("\033[1m Vulkan:\033[0m  %u.%u.%u\n", api_major, api_minor, api_patch);

    // Separator
    printf("\033[90m");
    for (int i = 0; i < cols; i++) printf("─");
    printf("\033[0m\n");

    // Memory
    printf("\033[1;33m Memory\033[0m\n");
    HeapInfo heaps[VK_MAX_MEMORY_HEAPS];
    uint32_t heap_count;
    gpu_get_memory(ctx, heaps, &heap_count);

    for (uint32_t i = 0; i < heap_count; i++) {
        VkMemoryHeapFlags flags = ctx->mem_props.memoryHeaps[i].flags;
        const char *type = (flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "VRAM" : "RAM ";

        char used_buf[32], budget_buf[32], size_buf[32];
        format_bytes(heaps[i].heap_usage, used_buf, sizeof(used_buf));
        format_bytes(heaps[i].heap_budget, budget_buf, sizeof(budget_buf));
        format_bytes(heaps[i].heap_size, size_buf, sizeof(size_buf));

        if (ctx->has_memory_budget && heaps[i].heap_budget > 0) {
            double frac = (double)heaps[i].heap_usage / (double)heaps[i].heap_budget;
            printf(" %s %d │ ", type, i);
            draw_bar(bar_width, frac, frac > 0.9 ? "\033[1;31m" : frac > 0.7 ? "\033[1;33m" : "\033[1;32m");
            printf(" │ %s / %s (%.1f%%)\n", used_buf, budget_buf, frac * 100.0);
        } else {
            printf(" %s %d │ %s (heap size: %s)\n", type, i, used_buf, size_buf);
        }
    }

    // Separator
    printf("\033[90m");
    for (int i = 0; i < cols; i++) printf("─");
    printf("\033[0m\n");

    // Power
    PowerReading power[8];
    int power_count = read_power_sensors(power, 8);
    if (power_count > 0) {
        printf("\033[1;35m Power\033[0m\n");
        for (int i = 0; i < power_count; i++) {
            printf(" %-28s │ %6.2f W\n", power[i].label, power[i].watts);
        }
        printf("\033[90m");
        for (int i = 0; i < cols; i++) printf("─");
        printf("\033[0m\n");
    }

    // Temps
    TempReading temps[16];
    int temp_count = read_temp_sensors(temps, 16);
    if (temp_count > 0) {
        printf("\033[1;31m Thermals\033[0m\n");
        for (int i = 0; i < temp_count; i++) {
            printf(" %-28s │ %5.1f °C\n", temps[i].label, temps[i].celsius);
        }
        printf("\033[90m");
        for (int i = 0; i < cols; i++) printf("─");
        printf("\033[0m\n");
    }

    printf("\n\033[90m Press Ctrl+C to exit │ Refresh: 1s\033[0m\n");

    fflush(stdout);
}

int main(void) {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    // Hide cursor
    printf("\033[?25l");

    GpuContext ctx;
    if (gpu_init(&ctx) != 0) {
        printf("\033[?25h");
        return 1;
    }

    while (running) {
        display(&ctx);
        // Sleep 1 second in 100ms increments so we catch signals quickly
        for (int i = 0; i < 10 && running; i++)
            usleep(100000);
    }

    // Show cursor, clear
    printf("\033[?25h\033[0m\n");
    gpu_destroy(&ctx);
    return 0;
}
