/* voodoo_pci.c: the Voodoo Graphics card's PCI configuration space, which the loader's PCI
 * slots reach (runtime/loader/slots.c, hw.h's voodoo_cfg_read, voodoo_cfg_write and
 * voodoo_cfg_map_bar0), and its initEnable word, which voodoo.c reads (vpci_init_enable).
 *
 * docs/analysis/hardware-usage.md, "Measured values the runtime answers with", "PCI
 * configuration": only the words the game read or wrote in MAME are modelled; any other
 * word gives the reason the loader's slot stops on.
 */
#include <string.h>

#include "hw.h"

/* The PCI configuration words (same section, "PCI configuration"): vendor 0x121A, device 1
 * (word 0); revision 2 (word 2); BAR0 (word 4) reads back the base written with bit 3 set. */
#define CFG_ID 0x0001121Au
#define CFG_CLASS_REV 0x00000002u
#define CFG_BAR0 4u
#define CFG_BAR0_TYPE 0x8u
#define CFG_INIT_ENABLE 0x10u   /* byte offset 0x40: initEnable */

static struct {
    uint32_t cfg[64];
    int bar0_set;
} vp;

int voodoo_cfg_read(uint32_t word, uint32_t *out, const char **why)
{
    switch (word) {
    case 0:
        *out = CFG_ID;
        return 0;
    case 2:
        *out = CFG_CLASS_REV;
        return 0;
    case CFG_BAR0:
        if (!vp.bar0_set) {
            *why = "BAR0 read before slot 0x110 mapped the card (its value then is not "
                   "measured)";
            return -1;
        }
        *out = (vp.cfg[CFG_BAR0] & ~0xFu) | CFG_BAR0_TYPE;
        return 0;
    default:
        *why = "a word the game never read in MAME (voodoo-reads.txt), so what it reads as is "
               "not known";
        return -1;
    }
}

/* The words the game wrote through slot 0x0F8 (measured, voodoo-reads.txt: hardware-usage.md,
 * "PCI configuration"): 1 (byte offset 0x04), 0x10 (0x40, initEnable), 0x11 (0x44), 0x12
 * (0x48), 0x30 (0xC0) and 0x38 (0xE0). BAR0 is written only by slot 0x110
 * (voodoo_cfg_map_bar0), so a BAR-sizing write never reaches it. */
static const uint8_t CFG_WRITTEN[] = {0x01, 0x10, 0x11, 0x12, 0x30, 0x38};

int voodoo_cfg_write(uint32_t word, uint32_t value, const char **why)
{
    for (size_t i = 0; i < sizeof CFG_WRITTEN; i++)
        if (CFG_WRITTEN[i] == word) {
            vp.cfg[word] = value;
            return 0;
        }
    *why = "a write of a word the game never wrote in MAME (it wrote byte offsets 0x04, 0x40, "
           "0x44, 0x48, 0xC0 and 0xE0, and BAR0 only through slot 0x110)";
    return -1;
}

void voodoo_cfg_map_bar0(uint32_t base)
{
    vp.cfg[CFG_BAR0] = base;
    vp.bar0_set = 1;
}

uint32_t vpci_init_enable(void)
{
    return vp.cfg[CFG_INIT_ENABLE];
}

void vpci_reset(void)
{
    memset(&vp, 0, sizeof vp);
}
