/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>

FUNC_NORETURN void z_thread_teardown(void)
{
	k_thread_abort(k_current_get());
	CODE_UNREACHABLE;
}

FUNC_NORETURN void k_thread_exit(void *result)
{
	k_thread_result_set(result);
	z_thread_teardown();
	CODE_UNREACHABLE;
}
