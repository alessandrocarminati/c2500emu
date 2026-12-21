/* Interrupt routing, see intc.h. */
#include <stdio.h>
#include "intc.h"
#include "state.h"
#include "cpu/musashi/m68k.h"

static uint32_t lines[8];     /* asserted level sources, bit per irq_source */
static uint32_t pulses[8];    /* latched pulse requests per level */
static intc_vector_fn vector_providers[8];   /* vectored sources, per level */

static void update_cpu(void)
{
    m68k_set_irq((unsigned int)intc_level());
}

void intc_reset(void)
{
    for (int i = 0; i < 8; i++)
        lines[i] = pulses[i] = 0;
    update_cpu();
}

int intc_level(void)
{
    for (int l = 7; l > 0; l--)
        if (lines[l] || pulses[l])
            return l;
    return 0;
}

void intc_set_line(int level, enum irq_source src, bool asserted)
{
    uint32_t before = lines[level];
    if (asserted)
        lines[level] |= 1u << src;
    else
        lines[level] &= ~(1u << src);
    if (lines[level] != before)
        update_cpu();
}

void intc_pulse(int level)
{
    pulses[level]++;
    update_cpu();
}

void intc_clear(int level)
{
    if (level <= 0 || level >= 8)
        return;
    if (pulses[level]) {
        pulses[level] = 0;
        update_cpu();
    }
}

void intc_set_vector_provider(int level, intc_vector_fn fn)
{
    if (level < 0 || level >= 8)
        return;
    vector_providers[level] = fn;
}

/* Called by Musashi while it takes an interrupt. */
int c2500_int_ack(int level)
{
    if (log_verbosity >= LOG_DEBUG + 1)
        log_msg(LOG_DEBUG, "intc", "ack level %d at pc %08x", level, m68k_get_reg(NULL, M68K_REG_PC));
    if (level > 0 && level < 8 && pulses[level]) {
        pulses[level] = 0;
        update_cpu();
    }
    if (level > 0 && level < 8 && vector_providers[level]) {
        unsigned int v = vector_providers[level]();
        if (v != 0 && v <= 255)
            return (int)v;
    }
    return M68K_INT_ACK_AUTOVECTOR;
}

void intc_state(state *s)
{
    state_field(s, "intc_lines", lines, sizeof lines);
    state_field(s, "intc_pulses", pulses, sizeof pulses);
}

void intc_info(FILE *fp)
{
    fprintf(fp, "intc: requested level %d;", intc_level());
    for (int l = 7; l > 0; l--)
        if (lines[l] || pulses[l])
            fprintf(fp, " L%d lines=%x pulses=%u", l, lines[l], pulses[l]);
    fprintf(fp, "\n");
}
