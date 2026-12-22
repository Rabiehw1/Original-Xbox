/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/xbox/nv2a/pgraph/flip.h"

static void test_flip_fields(void)
{
    uint32_t surface = 0x800abcde;

    /* An increment before SET_FLIP_MODULO must not divide by zero. */
    nv2a_flip_increment(&surface, NV_PGRAPH_SURFACE_READ_3D);
    g_assert_cmphex(surface, ==, 0x800abcde);

    nv2a_flip_set(&surface, NV_PGRAPH_SURFACE_MODULO_3D, 3);
    nv2a_flip_set(&surface, NV_PGRAPH_SURFACE_READ_3D, 2);
    nv2a_flip_set(&surface, NV_PGRAPH_SURFACE_WRITE_3D, 1);
    nv2a_flip_increment(&surface, NV_PGRAPH_SURFACE_READ_3D);
    g_assert_cmphex(surface, ==, 0xb01abcde);
    nv2a_flip_increment(&surface, NV_PGRAPH_SURFACE_WRITE_3D);
    g_assert_cmphex(surface, ==, 0xb02abcde);
}

#define ITERATIONS 100000

static void *flip_writer(void *opaque)
{
    for (int i = 0; i < ITERATIONS; i++) {
        nv2a_flip_increment(opaque, NV_PGRAPH_SURFACE_WRITE_3D);
    }
    return NULL;
}

static void test_flip_concurrent(void)
{
    uint32_t surface = 0x30000000;
    GThread *writer = g_thread_new("flip-writer", flip_writer, &surface);

    for (int i = 0; i < ITERATIONS + 1; i++) {
        nv2a_flip_increment(&surface, NV_PGRAPH_SURFACE_READ_3D);
    }
    g_thread_join(writer);
    g_assert_cmphex(surface, ==, 0x32100000);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/nv2a/flip/fields", test_flip_fields);
    g_test_add_func("/nv2a/flip/concurrent", test_flip_concurrent);
    return g_test_run();
}
