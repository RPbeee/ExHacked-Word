/*
 * glycin_fix.c - Workaround for libglycin RLIMIT_AS underflow on 128 MiB RAM.
 *
 * On Alpine Linux (gdk-pixbuf >= 2.44), libglycin computes the bwrap memory
 * limit by subtracting a fixed reserve from MemTotal, which saturates to 0
 * bytes on 128 MiB systems and causes bwrap/glycin-image-rs to SIGSEGV.
 *
 * Build on EX-word:
 *   gcc -shared -fPIC -O2 glycin_fix.c -o /usr/local/lib/libglycin_fix.so -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>

#define MIN_AS_BYTES (64ULL * 1024 * 1024)
#define FIX_AS_BYTES (256ULL * 1024 * 1024)

int setrlimit(int resource, const struct rlimit *rlim)
{
	static int (*real_fn)(int, const struct rlimit *);
	struct rlimit fixed;

	if (!real_fn)
		real_fn = dlsym(RTLD_NEXT, "setrlimit");
	if (resource == RLIMIT_AS && rlim && rlim->rlim_cur < MIN_AS_BYTES) {
		fixed.rlim_cur = FIX_AS_BYTES;
		fixed.rlim_max = FIX_AS_BYTES;
		return real_fn(resource, &fixed);
	}
	return real_fn(resource, rlim);
}

int prlimit(pid_t pid, int resource, const struct rlimit *new_limit,
	    struct rlimit *old_limit)
{
	static int (*real_fn)(pid_t, int, const struct rlimit *, struct rlimit *);
	struct rlimit fixed;

	if (!real_fn)
		real_fn = dlsym(RTLD_NEXT, "prlimit");
	if (resource == RLIMIT_AS && new_limit && new_limit->rlim_cur < MIN_AS_BYTES) {
		fixed.rlim_cur = FIX_AS_BYTES;
		fixed.rlim_max = FIX_AS_BYTES;
		return real_fn(pid, resource, &fixed, old_limit);
	}
	return real_fn(pid, resource, new_limit, old_limit);
}
