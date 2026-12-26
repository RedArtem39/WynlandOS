/*
 * WynlandOS - PCI Bus Driver Implementation
 */

#include <wynland/pci.h>
#include <wynland/spinlock.h>

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" :: "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t val;
    __asm__ volatile("inl %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

/* The standard 256 bytes of configuration space through ports CF8/CFC:
   every PC has them. (ECAM -- drivers/acpi/acpi.c, MCFG -- is for the
   extended space past 256, which nothing here reads yet.) */
/* One address register for the whole machine: its write and the data
   access after it are one step, or another core's access in between
   (the GPU driver's thread setting MSI up while /sys answers Mesa's PCI
   questions) sends the data to the wrong device's register. (ACPI's own
   accesses, drivers/acpi/acpi.c, are under it too.) */
Spinlock g_pci_lock = SPINLOCK_INIT("pci");

uint32_t pci_read_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address = (uint32_t)((bus << 16) | (slot << 11) |
                                  (func << 8) | (offset & 0xfc) | ((uint32_t)0x80000000));
    uint64_t f = spin_lock_irqsave(&g_pci_lock);
    outl(0xCF8, address);
    uint32_t v = inl(0xCFC);
    spin_unlock_irqrestore(&g_pci_lock, f);
    return v;
}

void pci_write_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t value) {
    uint32_t address = (uint32_t)((bus << 16) | (slot << 11) |
                                  (func << 8) | (offset & 0xfc) | ((uint32_t)0x80000000));
    uint64_t f = spin_lock_irqsave(&g_pci_lock);
    outl(0xCF8, address);
    outl(0xCFC, value);
    spin_unlock_irqrestore(&g_pci_lock, f);
}

/* A search of every bus is thousands of port accesses, and a kernel thread
   runs with interrupts off: a moment for them between two buses (no
   spinlock held). */
void pci_scan_breath(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0" : "=r"(f));
    if (!(f & 0x200)) __asm__ volatile("sti; nop; cli" ::: "memory");
}

bool pci_find_device(uint8_t class_code, uint8_t subclass, PciDevice *out_dev) {
    for (uint16_t bus = 0; bus < 256; bus++) {
        pci_scan_breath();
        for (uint8_t slot = 0; slot < 32; slot++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint32_t reg0 = pci_read_config(bus, slot, func, 0x00);
                uint16_t vendor_id = reg0 & 0xFFFF;
                if (vendor_id == 0xFFFF) {
                    if (func == 0) break; // If function 0 is not present, skip other functions
                    continue;
                }
                
                uint32_t reg8 = pci_read_config(bus, slot, func, 0x08);
                uint8_t dev_class = (reg8 >> 24) & 0xFF;
                uint8_t dev_subclass = (reg8 >> 16) & 0xFF;
                uint8_t dev_prog_if = (reg8 >> 8) & 0xFF;
                
                if (dev_class == class_code && dev_subclass == subclass) {
                    out_dev->bus = bus;
                    out_dev->slot = slot;
                    out_dev->func = func;
                    out_dev->vendor_id = vendor_id;
                    out_dev->device_id = (reg0 >> 16) & 0xFFFF;
                    out_dev->class_code = dev_class;
                    out_dev->subclass = dev_subclass;
                    out_dev->prog_if = dev_prog_if;
                    out_dev->bar5 = pci_read_config(bus, slot, func, 0x24);
                    return true;
                }
            }
        }
    }
    return false;
}
