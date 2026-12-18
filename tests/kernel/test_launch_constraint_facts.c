// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ABI and caller-fact verification for k27-launch-constraint-data-caller-facts.patch
// (macOS 27.3 build 26C62 AppleMobileFileIntegrity LaunchFacts KPIs).
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t cs_launch_type_t;
#define CS_LAUNCH_TYPE_NONE 0

#include "lcd_abi.h"

_Static_assert(sizeof(struct launch_constraint_data) == 4, "launch_constraint_data size");
_Static_assert(offsetof(struct launch_constraint_data, launch_type) == 0, "launch_type offset");
_Static_assert(offsetof(struct launch_constraint_data, is_exec) == 1, "is_exec offset");
_Static_assert(offsetof(struct launch_constraint_data, caller_is_platform_binary) == 2,
               "caller_is_platform_binary offset");
_Static_assert(offsetof(struct launch_constraint_data, caller_is_xpc_launcher) == 3,
               "caller_is_xpc_launcher offset");
_Static_assert(IMGPF2_CALLER_IS_PLATFORM_BINARY == 0x00000004u, "platform binary flag");
_Static_assert(IMGPF2_CALLER_IS_XPC_LAUNCHER == 0x00000008u, "xpc launcher flag");

typedef struct fake_proc {
	int platform;
	const char *identity;
} *proc_t;

struct image_params {
	int ip_flags;
	unsigned int ip_flags2;
};

#define IMGPF_EXEC 0x00000100

static int
csproc_get_platform_binary(proc_t p)
{
	return p->platform;
}

static const char *
csproc_get_identity(proc_t p)
{
	return p->identity;
}

#include "lcd_impl.h"

static struct launch_constraint_data
populate_lcd(uint8_t launch_type, const struct image_params *imgp)
{
#include "lcd_init.h"
	lcd.launch_type = launch_type;
	return lcd;
}

int
main(void)
{
	struct fake_proc launchd = { .platform = 1, .identity = "com.apple.xpc.launchd" };
	struct fake_proc xpcproxy = { .platform = 1, .identity = "com.apple.xpc.proxy" };
	struct fake_proc nonplat_launchd = { .platform = 0, .identity = "com.apple.xpc.launchd" };
	struct fake_proc spoof = { .platform = 0, .identity = "com.apple.xpc.launchd.evil" };
	struct fake_proc spoof2 = { .platform = 1, .identity = "com.apple.xpc.proxy2" };
	struct fake_proc trunc1 = { .platform = 1, .identity = "com.apple.xpc.launch" };
	struct fake_proc trunc2 = { .platform = 1, .identity = "com.apple.xpc.prox" };
	struct fake_proc anon = { .platform = 0, .identity = NULL };

	struct image_params img = { .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&launchd, &img);
	struct launch_constraint_data lcd = populate_lcd(1, &img);
	assert(lcd.launch_type == 1);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = IMGPF_EXEC, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&xpcproxy, &img);
	lcd = populate_lcd(3, &img);
	assert(launch_constraint_data_get_is_exec(&lcd));
	assert(launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&nonplat_launchd, &img);
	lcd = populate_lcd(0, &img);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(!launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = IMGPF_EXEC, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&spoof, &img);
	lcd = populate_lcd(0, &img);
	assert(launch_constraint_data_get_is_exec(&lcd));
	assert(!launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(!launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&spoof2, &img);
	lcd = populate_lcd(0, &img);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(!launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&trunc1, &img);
	lcd = populate_lcd(0, &img);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(!launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&trunc2, &img);
	lcd = populate_lcd(0, &img);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(!launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	img = (struct image_params){ .ip_flags = 0, .ip_flags2 = 0 };
	exec_record_caller_launch_facts(&anon, &img);
	lcd = populate_lcd(0, &img);
	assert(!launch_constraint_data_get_is_exec(&lcd));
	assert(!launch_constraint_data_get_caller_is_platform_binary(&lcd));
	assert(!launch_constraint_data_get_caller_is_xpc_launcher(&lcd));

	return 0;
}
