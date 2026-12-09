/* Run the Darwin Vulkan probes using an existing read-only runtime disk. */
#include "init.h"

#define SYS_wait4       7
#define SYS_chdir       12
#define SYS_execve      59
#define SYS_chroot      61
#define SYS_dup2        90
#define SYS_mkdir       136
#define SYS_mount       167
#define SYS_posix_spawn 244
#define O_CREATE_WRITE  (0x200 | 0x400 | 1)

/* /gpu/NAME into the file TO */
static int
copy_file(const char *name, const char *to)
{
	char from[96] = "/gpu/";
	char bytes[8192];
	long input, output, got;

	if (length(name) + sizeof("/gpu/") > sizeof(from))
		return 1;
	for (size_t i = 0; i <= length(name); i++)
		from[i + sizeof("/gpu/") - 1] = name[i];
	input = syscall6(SYS_open, (long)from, 0, 0, 0, 0, 0);
	if (input < 0)
		return 1;
	output = syscall6(SYS_open, (long)to, O_CREATE_WRITE, 0755, 0, 0, 0);
	if (output < 0) {
		syscall6(SYS_close, input, 0, 0, 0, 0, 0);
		return 1;
	}
	while ((got = syscall6(SYS_read, input, (long)bytes, sizeof(bytes), 0, 0, 0)) > 0) {
		long offset = 0;
		while (offset < got) {
			long wrote = syscall6(SYS_write, output, (long)(bytes + offset), got - offset, 0, 0, 0);
			if (wrote <= 0) {
				got = -1;
				break;
			}
			offset += wrote;
		}
		if (got < 0)
			break;
	}
	syscall6(SYS_close, output, 0, 0, 0, 0, 0);
	syscall6(SYS_close, input, 0, 0, 0, 0, 0);
	return got < 0;
}

static int
copy_bundle_file(const char *name)
{
	char to[96] = "/mnt/hakios/";

	if (length(name) + sizeof("/mnt/hakios/") > sizeof(to))
		return 1;
	for (size_t i = 0; i <= length(name); i++)
		to[i + sizeof("/mnt/hakios/") - 1] = name[i];
	return copy_file(name, to);
}

int
vulkan_chroot_run(int argc, char **argv)
{
	char *env[9] = { "VK_DRIVER_FILES=/hakios/icd.json", "TU_DEBUG=startup",
	    "MESA_SHADER_CACHE_DISABLE=1", "HOME=/tmp", NULL };
	long error;

	/* NAME=VALUE words before the program join its environment */
	for (size_t used = 4; argc > 2 && used < 8; used++) {
		size_t i = 0;

		while (argv[1][i] != 0 && argv[1][i] != '=')
			i++;
		if (argv[1][i] != '=')
			break;
		env[used] = argv[1];
		env[used + 1] = NULL;
		argv++;
		argc--;
	}
	if (argc < 2)
		return 1;
	long console_fd = syscall6(SYS_open, (long)"/dev/console", 2, 0, 0, 0, 0);
	if (console_fd >= 0) {
		for (int i = 0; i < 3; i++)
			syscall6(SYS_dup2, console_fd, i, 0, 0, 0, 0);
		if (console_fd > 2)
			syscall6(SYS_close, console_fd, 0, 0, 0, 0, 0);
	}
	error = syscall6(SYS_chroot, (long)"/mnt", 0, 0, 0, 0, 0);
	if (!error)
		error = syscall6(SYS_chdir, (long)"/", 0, 0, 0, 0, 0);
	if (!error)
		error = syscall6(SYS_execve, (long)argv[1], (long)(argv + 1), (long)env, 0, 0, 0);
	say("Vulkan guest: exec failed: ");
	say_error(error);
	say("\n");
	return 1;
}

static int
run_in_runtime(char **args)
{
	char *env[] = { NULL };
	int32_t pid = 0, status = 0;

	if (syscall6(SYS_posix_spawn, (long)&pid, (long)args[0], 0, (long)args, (long)env, 0) ||
	    syscall6(SYS_wait4, pid, (long)&status, 0, 0, 0, 0) != pid)
		return 1;
	if (status) {
		say("Vulkan guest: child status ");
		say_number((uint32_t)status);
		say("\n");
	}
	return status != 0;
}

void
vulkan_boot_test(unsigned mode)
{
	static const char *const files[] = {
		"lib/libvulkan.1.dylib", "lib/libvulkan_freedreno.dylib", "icd.json",
		"vkfill", "vkdisplay", "vk-triangle", "triangle.vert.spv", "triangle.frag.spv"
	};
	char *fill[] = { "/sbin/launchd", "vkchroot", "/hakios/vkfill", NULL };
	char *display[] = { "/sbin/launchd", "vkchroot", "/hakios/vkdisplay", NULL };
	char *present[] = { "/sbin/launchd", "vkchroot", "/hakios/vkdisplay", "--present", NULL };
	char *preview[] = { "/sbin/launchd", "vkchroot", "/hakios/vkdisplay", "--preview", NULL };
	char *cube[] = { "/sbin/launchd", "vkchroot", "/hakios/vkcube", "--wsi", "display",
	    "--c", mode == 5 ? "900" : "90", "--suppress_popups", NULL };
	char *triangle[] = { "/sbin/launchd", "vkchroot", "/hakios/vk-triangle",
	    "/hakios/triangle.vert.spv", "/hakios/triangle.frag.spv", "--present-alternating", NULL };
	const char *step = "mount runtime";
	long error = syscall6(SYS_mount, (long)"apfs", (long)"/mnt", 1, (long)"/dev/rvblk0", 0, 0);
	if (error)
		goto failed;
	step = "mount devfs";
	error = syscall6(SYS_mount, (long)"devfs", (long)"/mnt/dev", 0, (long)"devfs", 0, 0);
	if (error)
		goto failed;
	step = "mount probe bundle";
	error = syscall6(SYS_mount, (long)"ramfs", (long)"/mnt/hakios", 0, (long)"ramfs", 0, 0);
	if (error)
		goto failed;
	error = syscall6(SYS_mkdir, (long)"/mnt/hakios/lib", 0755, 0, 0, 0, 0);
	if (error)
		goto failed;
	if (mode == 7) {
		/* Metal finds its plug-in at /System/Library/Extensions/HakiosMetal.bundle, and the runtime disk is
		 * read-only: a ramfs over that directory holds the bundle (and hides the runtime's own extensions,
		 * which a process on this GPU has no use for) */
		/* (the runtime disk lacks /usr/lib/libobjc-trampolines.dylib, which the plug-in's stand-ins need: dyld
		 * finds it by its leaf name in /hakios/lib) */
		char *api[] = { "/sbin/launchd", "vkchroot", "DYLD_LIBRARY_PATH=/hakios/lib", "/hakios/metal-api",
		    "/hakios/metal-api.metallib", NULL };
		step = "mount extensions";
		error = syscall6(SYS_mount, (long)"ramfs", (long)"/mnt/System/Library/Extensions", 0, (long)"ramfs", 0, 0);
		if (error)
			goto failed;
		step = "HakiosMetal.bundle";
		error = syscall6(SYS_mkdir, (long)"/mnt/System/Library/Extensions/HakiosMetal.bundle", 0755, 0, 0, 0, 0);
		if (error)
			goto failed;
		if (copy_file("HakiosMetal", "/mnt/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal") ||
		    copy_file("HakiosMetal.plist", "/mnt/System/Library/Extensions/HakiosMetal.bundle/Info.plist"))
			goto failed;
		step = "libobjc-trampolines.dylib";
		if (copy_file("libobjc-trampolines.dylib", "/mnt/hakios/lib/libobjc-trampolines.dylib"))
			goto failed;
		step = "metal-api";
		if (copy_bundle_file("metal-api") || copy_bundle_file("metal-api.metallib") || run_in_runtime(api))
			goto failed;
		say("Metal guest: passed\n");
		return;
	}
	if (mode == 6) {
		char *stereo[] = { "/sbin/launchd", "vkchroot", "/hakios/metal-stereo", NULL };
		step = "metal-stereo";
		if (copy_bundle_file("metal-stereo") || run_in_runtime(stereo))
			goto failed;
		say("Metal guest: passed\n");
		return;
	}
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (copy_bundle_file(files[i])) {
			step = files[i];
			goto failed;
		}
	}
	step = "Vulkan probes";
	int failed;
	switch (mode) {
	case 2:
		failed = run_in_runtime(present) || run_in_runtime(present);
		break;
	case 3:
		failed = run_in_runtime(preview);
		break;
	case 4:
	case 5:
		step = "vkcube";
		failed = copy_bundle_file("vkcube") || run_in_runtime(cube);
		break;
	default:
		failed = run_in_runtime(display) || run_in_runtime(fill) ||
		    run_in_runtime(fill) || run_in_runtime(triangle);
		break;
	}
	if (failed)
		goto failed;
	say("Vulkan guest: passed\n");
	return;
failed:
	say(mode >= 6 ? "Metal guest: failed at " : "Vulkan guest: failed at ");
	say(step);
	if (error) {
		say(": ");
		say_error(error);
	}
	say("\n");
}
