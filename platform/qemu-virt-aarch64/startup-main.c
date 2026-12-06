/*
 * Startup for the QEMU "virt" machine (aarch64, GICv2, PL011), written for the Phoenix CAN project
 * from the structure of the Raspberry Pi 5 board startup in the QNX BSP source (Apache 2.0).
 * The device tree QEMU passes in x0 is used for RAM, timer, PSCI and CPU count.
 */
#include <startup.h>
#include <arm/pl011.h>
#include <aarch64/gic_v2.h>
#include <aarch64/psci.h>

#define VIRT_GICD  0x08000000UL
#define VIRT_GICC  0x08010000UL

int main(const int argc, char ** const argv)
{
    int opt;
    const struct debug_device debug_devices[] = {
        {   .name = "pl011",
            .defaults[DEBUG_DEV_CONSOLE] = "0x09000000.115200.24000000",
            .init = init_pl011,
            .put = put_pl011,
            .callouts[DEBUG_DISPLAY_CHAR] = &display_char_pl011,
            .callouts[DEBUG_POLL_KEY] = &poll_key_pl011,
            .callouts[DEBUG_BREAK_DETECT] = &break_detect_pl011,
        },
    };

    select_debug(&debug_devices[0], sizeof(debug_devices[0]));
    while ((opt = getopt(argc, argv, COMMON_OPTIONS_STRING)) != -1) {
        handle_common_option(opt);
    }
    select_debug(debug_devices, sizeof(debug_devices));

    /* QEMU passes the device tree address in x0 (same as option -u reg) */
    if (fdt == NULL) {
        fdt_boot_option = FDT_BOOTOPT_ADDRPASS_BY_REG;
        fdt_init_bootopt();
    }
    cpu_freq = 1000000000UL;    /* only informational under QEMU */
    cycles_freq = 0;
    timer_freq = 0;

    if (init_raminfo_fdt() == 0) {
        kprintf("qemu-virt: no RAM found in the device tree\n");
    }
    /* Remove RAM used by modules in the image */
    alloc_ram(shdr->ram_paddr, shdr->ram_size, 1);

    if (fdt_psci_configure() == 0) kprintf("qemu-virt: no PSCI in the device tree\n");

    init_smp();

    if (shdr->flags1 & STARTUP_HDR_FLAGS1_VIRTUAL) init_mmu();

    init_intrinfo();
    init_qtime();
    init_cacheattr();
    init_cpuinfo();
    init_hwinfo();

    add_typed_string(_CS_MACHINE, "QEMU virt (aarch64)");
    init_system_private();
    print_syspage();
    return 0;
}

void init_intrinfo(void)
{
    gic_v2_init(VIRT_GICD, VIRT_GICC);
}

void init_asinfo(const unsigned mem) { (void)mem; }

unsigned board_smp_num_cpu(void) { return fdt_num_cpu(); }

uint64_t psci_cpu_id(unsigned const cpu) { return cpu; }

void board_smp_init(struct smp_entry *smp, const unsigned num_cpus)
{
    (void)num_cpus;
    smp->send_ipi = (void *)&sendipi_gic_v2;
}

int board_smp_start(const unsigned cpu, void (*start)(void)) { return psci_smp_start(cpu, start); }

unsigned board_smp_adjust_num(const unsigned cpu) { return cpu; }
