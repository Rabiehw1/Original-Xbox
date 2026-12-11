/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/xbox/mcpx/apu/dsp/interp/dsp_cpu.h"

static dsp_core_t dsp;

static void step(uint32_t op, uint32_t extension)
{
    dsp56k_write_memory(&dsp, DSP_SPACE_P, dsp.pc, op);
    dsp56k_write_memory(&dsp, DSP_SPACE_P, dsp.pc + 1, extension);
    dsp56k_execute_instruction(&dsp);
}

static void test_bitfields(void)
{
    dsp56k_reset_cpu(&dsp);
    dsp.registers[DSP_REG_B0] = 0xabcde0;
    step(0x0c1890, 0x008004);  /* EXTRACTU #8:4,B,A */
    g_assert_cmphex(dsp.registers[DSP_REG_A0], ==, 0xde);
    dsp.registers[DSP_REG_X0] = 0x17;
    step(0x0c1940, 0x004004);  /* INSERT #4:4,X0,A */
    g_assert_cmphex(dsp.registers[DSP_REG_A0], ==, 0x7e);

    dsp.registers[DSP_REG_SR] = 1u << DSP_SR_SA;
    dsp.registers[DSP_REG_B0] = 0xabcd00;
    step(0x0c1890, 0x080400);
    g_assert_cmphex(dsp.registers[DSP_REG_A0], ==, 0xbc00);
    dsp.registers[DSP_REG_X0] = 0x1700;
    step(0x0c1940, 0x041400);  /* 16-bit INSERT encodes offset + 16. */
    g_assert_cmphex(dsp.registers[DSP_REG_A0], ==, 0x7c00);
    g_assert_cmphex(dsp.pc, ==, 8);
}

static void test_arithmetic(void)
{
    dsp56k_reset_cpu(&dsp);
    dsp.registers[DSP_REG_A2] = 0x80;
    dsp.registers[DSP_REG_X0] = 56;
    step(0x0c1e69, 0);  /* ASR X0,A,B */
    g_assert_cmphex(dsp.registers[DSP_REG_B2], ==, 0xff);
    g_assert_cmphex(dsp.registers[DSP_REG_B1], ==, 0xffffff);
    g_assert_cmphex(dsp.registers[DSP_REG_B0], ==, 0xffffff);
    step(0x0c1e02, 0);  /* CLB B,A */
    g_assert_cmphex(dsp.registers[DSP_REG_A1], ==, 0xffffd1);
    dsp.registers[DSP_REG_X0] = 1;
    dsp.registers[DSP_REG_A2] = 0x40;
    step(0x0c1e49, 0);  /* ASL X0,A,B */
    g_assert_cmphex(dsp.registers[DSP_REG_B2], ==, 0x81);
    g_assert_true(dsp.registers[DSP_REG_SR] & (1u << DSP_SR_V));
    dsp.registers[DSP_REG_B1] = 0xab;
    step(0x0c1ec9, 0);  /* LSR #4,B */
    g_assert_cmphex(dsp.registers[DSP_REG_B1], ==, 0x0a);
    g_assert_true(dsp.registers[DSP_REG_SR] & (1u << DSP_SR_C));
}

static void test_control_and_memory(void)
{
    dsp56k_reset_cpu(&dsp);
    step(0x0d100a, 6);  /* BSEQ not taken */
    g_assert_cmpuint(dsp.pc, ==, 2);
    g_assert_cmpuint(dsp.registers[DSP_REG_SP], ==, 0);
    dsp.registers[DSP_REG_SR] = 1u << DSP_SR_Z;
    step(0x0d100a, 6);  /* BSEQ taken */
    g_assert_cmpuint(dsp.pc, ==, 8);
    step(0x00000c, 0);  /* RTS */
    g_assert_cmpuint(dsp.pc, ==, 4);
    dsp.registers[DSP_REG_R2] = 9;
    dsp.registers[DSP_REG_X0] = 0x123456;
    step(0x0b7284, 3);  /* MOVE X0,Y:(R2+3) */
    step(0x0b72c6, 3);  /* MOVE Y:(R2+3),Y0 */
    g_assert_cmphex(dsp.registers[DSP_REG_Y0], ==, 0x123456);
    dsp56k_write_memory(&dsp, DSP_SPACE_Y, DSP_YRAM_SIZE, 1);
    g_assert_cmphex(dsp56k_read_memory(&dsp, DSP_SPACE_Y, DSP_YRAM_SIZE), ==, 0);
    dsp56k_write_memory(&dsp, DSP_SPACE_X, DSP_MIXBUFFER_BASE, 0xabcdef);
    g_assert_cmphex(dsp56k_read_memory(&dsp, DSP_SPACE_X, 0xc00), ==, 0xabcdef);
    dsp56k_write_memory(&dsp, DSP_SPACE_X, DSP_XRAM_SIZE, 0x11);
    dsp56k_write_memory(&dsp, DSP_SPACE_X, DSP_MIXBUFFER_BASE + DSP_MIXBUFFER_SIZE, 0x22);
    g_assert_cmphex(dsp56k_read_memory(&dsp, DSP_SPACE_X, DSP_XRAM_SIZE), ==, 0);
    g_assert_cmphex(dsp56k_read_memory(&dsp, DSP_SPACE_X, DSP_MIXBUFFER_BASE + DSP_MIXBUFFER_SIZE), ==, 0);
    g_assert_cmphex(dsp56k_read_memory(&dsp, DSP_SPACE_X, 0xc00), ==, 0xabcdef);
    dsp56k_write_memory(&dsp, DSP_SPACE_X, 9, 5);
    step(0x066210, 3);  /* DOR X:(R2),PC+3 */
    g_assert_cmpuint(dsp.registers[DSP_REG_LA], ==, 11);
    g_assert_cmpuint(dsp.registers[DSP_REG_LC], ==, 5);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/xbox/dsp/bitfields", test_bitfields);
    g_test_add_func("/xbox/dsp/arithmetic", test_arithmetic);
    g_test_add_func("/xbox/dsp/control-and-memory", test_control_and_memory);
    return g_test_run();
}
