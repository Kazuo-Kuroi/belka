/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-08
 * SPDX-License-Identifier: MIT
 */

/*
 * I/O APIC driver: routes global system interrupts (GSIs) to vectors.
 *
 * Every pin starts masked. ioapic_route() programs a pin for a vector,
 * trigger mode, and polarity, delivered in physical mode to one local
 * APIC, and leaves it masked; ioapic_unmask() enables it. A spin lock
 * per I/O APIC keeps the select/window register pairs together.
 *
 * Under interrupt remapping (vtd.c) a pin's entry names its remapping
 * entry instead of a destination. Each pin's route is kept, so that
 * the pins routed before remapping came on are rewritten when it does
 * (ioapic_reroute).
 */

#include <stddef.h>
#include <stdint.h>

#include <sys/spinlock.h>
#include <sys/systm.h>

#include <machine/acpi_machdep.h>
#include <machine/ioapic.h>

#include <vm/hat.h>
#include <vm/kva.h>

struct ioapic {
        volatile uint32_t *io_regs;
        struct spinlock io_lock;
        uint32_t        io_id;
        uint32_t        io_gsi_base;
        unsigned int    io_npins;
        struct ioapic_pin {
                uint8_t         ip_routed, ip_level, ip_actlow, ip_vector;
                uint32_t        ip_dest;
        } io_pin[IOAPIC_MAXPINS];
};

#define IOAPIC_RTE_REMAP        (UINT32_C(1) << 16)     /* in the high word */
#define IOAPIC_RTE_HANDLE_SHIFT 17                      /* in the high word */
#define IOAPIC_RTE_HANDLE15     (UINT32_C(1) << 11)

static struct ioapic ioapics[MADT_MAXIOAPIC];
static unsigned int nioapics;

static uint32_t ioapic_read(struct ioapic *, unsigned int);
static void ioapic_write(struct ioapic *, unsigned int, uint32_t);
static struct ioapic *ioapic_for_gsi(uint32_t, unsigned int *);
static void ioapic_set_mask(uint32_t, int);
static void ioapic_program(struct ioapic *, unsigned int, int);

/* Callers hold io_lock. */
static uint32_t
ioapic_read(struct ioapic *io, unsigned int reg)
{
        io->io_regs[IOAPIC_REGSEL / 4] = reg;
        return io->io_regs[IOAPIC_WINDOW / 4];
}

static void
ioapic_write(struct ioapic *io, unsigned int reg, uint32_t value)
{
        io->io_regs[IOAPIC_REGSEL / 4] = reg;
        io->io_regs[IOAPIC_WINDOW / 4] = value;
}

static struct ioapic *
ioapic_for_gsi(uint32_t gsi, unsigned int *pinp)
{
        for (unsigned int i = 0; i < nioapics; i++) {
                struct ioapic *io = &ioapics[i];

                if (gsi >= io->io_gsi_base &&
                    gsi < io->io_gsi_base + io->io_npins) {
                        *pinp = gsi - io->io_gsi_base;
                        return io;
                }
        }
        return NULL;
}

void
ioapic_init(void)
{
        for (unsigned int i = 0; i < madt.mt_nioapic; i++) {
                struct ioapic *io = &ioapics[nioapics];
                int s;

                io->io_regs = kva_map_phys(madt.mt_ioapic[i].mi_addr, 0x20,
                    HAT_WRITE | HAT_NOCACHE);
                spinlock_init(&io->io_lock, "ioapic");
                io->io_id = madt.mt_ioapic[i].mi_id;
                io->io_gsi_base = madt.mt_ioapic[i].mi_gsi_base;

                s = spin_lock(&io->io_lock);
                io->io_npins = ((ioapic_read(io, IOAPIC_REG_VER) >> 16) &
                    0xff) + 1;
                if (io->io_npins > IOAPIC_MAXPINS)
                        io->io_npins = IOAPIC_MAXPINS;
                for (unsigned int pin = 0; pin < io->io_npins; pin++) {
                        ioapic_write(io, IOAPIC_REDTBL(pin) + 1, 0);
                        ioapic_write(io, IOAPIC_REDTBL(pin),
                            IOAPIC_RTE_MASKED);
                }
                spin_unlock(&io->io_lock, s);

                printf("ioapic%u: id %u at %#jx, GSIs %u-%u\n", nioapics,
                    io->io_id, (uintmax_t)madt.mt_ioapic[i].mi_addr,
                    io->io_gsi_base, io->io_gsi_base + io->io_npins - 1);
                nioapics++;
        }
}

/*
 * Route gsi to vector on the local APIC dest, masked. Returns 0, or -1
 * if no I/O APIC serves gsi or dest does not fit physical xAPIC
 * addressing.
 */
int
ioapic_route(uint32_t gsi, int vector, int level, int active_low,
    uint32_t dest)
{
        unsigned int pin;
        struct ioapic *io = ioapic_for_gsi(gsi, &pin);
        struct ioapic_pin *ip;

        if (io == NULL || dest > 0xff)
                return -1;
        ip = &io->io_pin[pin];
        ip->ip_vector = (uint8_t)vector;
        ip->ip_level = level != 0;
        ip->ip_actlow = active_low != 0;
        ip->ip_dest = dest;
        ip->ip_routed = 1;
        ioapic_program(io, pin, 1);
        return 0;
}

/*
 * Write pin's entry from its route, masked or not: in the remappable
 * format if remapping covers it, else to its destination.
 */
static void
ioapic_program(struct ioapic *io, unsigned int pin, int masked)
{
        const struct ioapic_pin *ip = &io->io_pin[pin];
        uint32_t low = ip->ip_vector, high;
        unsigned int idx;
        int s;

        if (ip->ip_level)
                low |= IOAPIC_RTE_LEVEL;
        if (ip->ip_actlow)
                low |= IOAPIC_RTE_ACTLOW;
        if (vtd_ioapic_remap(io->io_id, io->io_gsi_base + pin, ip->ip_vector,
            ip->ip_level, ip->ip_dest, &idx) == 0) {
                high = IOAPIC_RTE_REMAP |
                    ((idx & 0x7fff) << IOAPIC_RTE_HANDLE_SHIFT);
                if ((idx & 0x8000) != 0)
                        low |= IOAPIC_RTE_HANDLE15;
        } else {
                high = ip->ip_dest << IOAPIC_RTE_DEST_SHIFT;
        }
        s = spin_lock(&io->io_lock);
        ioapic_write(io, IOAPIC_REDTBL(pin), IOAPIC_RTE_MASKED);
        ioapic_write(io, IOAPIC_REDTBL(pin) + 1, high);
        ioapic_write(io, IOAPIC_REDTBL(pin), masked ? low | IOAPIC_RTE_MASKED :
            low);
        spin_unlock(&io->io_lock, s);
}

/*
 * Interrupt remapping has come on: every routed pin rewritten, masked
 * or not as it was.
 */
void
ioapic_reroute(void)
{
        for (unsigned int i = 0; i < nioapics; i++) {
                struct ioapic *io = &ioapics[i];

                for (unsigned int pin = 0; pin < io->io_npins; pin++) {
                        uint32_t low;
                        int s;

                        if (!io->io_pin[pin].ip_routed)
                                continue;
                        s = spin_lock(&io->io_lock);
                        low = ioapic_read(io, IOAPIC_REDTBL(pin));
                        spin_unlock(&io->io_lock, s);
                        ioapic_program(io, pin,
                            (low & IOAPIC_RTE_MASKED) != 0);
                }
        }
}

static void
ioapic_set_mask(uint32_t gsi, int masked)
{
        unsigned int pin;
        struct ioapic *io = ioapic_for_gsi(gsi, &pin);
        uint32_t low;
        int s;

        if (io == NULL)
                return;
        s = spin_lock(&io->io_lock);
        low = ioapic_read(io, IOAPIC_REDTBL(pin));
        if (masked)
                low |= IOAPIC_RTE_MASKED;
        else
                low &= ~(uint32_t)IOAPIC_RTE_MASKED;
        ioapic_write(io, IOAPIC_REDTBL(pin), low);
        spin_unlock(&io->io_lock, s);
}

void
ioapic_mask(uint32_t gsi)
{
        ioapic_set_mask(gsi, 1);
}

void
ioapic_unmask(uint32_t gsi)
{
        ioapic_set_mask(gsi, 0);
}

unsigned int
ioapic_npins(void)
{
        unsigned int n = 0;

        for (unsigned int i = 0; i < nioapics; i++)
                n += ioapics[i].io_npins;
        return n;
}
