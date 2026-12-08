/*
 * glycin_fix.c - Workaround for libglycin RLIMIT_AS underflow on 128 MiB RAM.
 *
 * On Alpine Linux (gdk-pixbuf >= 2.44), libglycin computes the bwrap memory
 * limit by subtracting a fixed reserve from MemTotal, which saturates to 0
 * bytes on 128 MiB systems and causes bwrap/glycin-image-rs to SIGSEGV.
 *
 * Notes:
 *  - A too-small RLIMIT_AS soft limit is raised to FIX_AS_BYTES, but never
 *    above the process's existing hard limit (no EPERM, no hard-limit raise).
 *  - Real functions are resolved lazily with atomic accesses (thread safe;
 *    the race is benign as dlsym returns the same value). If one cannot be
 *    resolved the hook fails with ENOSYS instead of crashing.
 *  - setrlimit64/prlimit64 are hooked too (musl/glibc may bind to them).
 *
 * Build on EX-word:
 *   gcc -shared -fPIC -O2 glycin_fix.c -o /usr/local/lib/libglycin_fix.so -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <sys/resource.h>
#include <unistd.h>

/* musl may map the *64 names to the plain ones via macros; define both. */
#undef setrlimit64
#undef prlimit64

#define MIN_AS_BYTES (64ULL * 1024 * 1024)
#define FIX_AS_BYTES (256ULL * 1024 * 1024)

typedef int (*prlimit_fn)(pid_t, int, const struct rlimit *, struct rlimit *);
typedef int (*setrlimit_fn)(int, const struct rlimit *);

/* Resolve `name` (then `alt`) via RTLD_NEXT, caching the result atomically. */
static void *resolve(void **cache, const char *name, const char *alt)
{
	void *p = __atomic_load_n(cache, __ATOMIC_ACQUIRE);

	if (!p) {
		p = dlsym(RTLD_NEXT, name);
		if (!p && alt)
			p = dlsym(RTLD_NEXT, alt);
		if (p)
			__atomic_store_n(cache, p, __ATOMIC_RELEASE);
	}
	return p;
}

/*
 * If *new asks for a too-small RLIMIT_AS, build a corrected limit in *fixed
 * (clamped to the current hard limit) and return 1; otherwise return 0.
 */
static int fix_as(prlimit_fn get, pid_t pid, int resource,
		  const struct rlimit *new, struct rlimit *fixed)
{
	struct rlimit cur;
	rlim_t soft = FIX_AS_BYTES, hard;

	if (resource != RLIMIT_AS || !new || new->rlim_cur >= MIN_AS_BYTES)
		return 0;
	if (!get || get(pid, RLIMIT_AS, NULL, &cur) != 0)
		return 0;
	if (soft > cur.rlim_max)
		soft = cur.rlim_max;
	hard = new->rlim_max > soft ? new->rlim_max : soft;
	if (hard > cur.rlim_max)
		hard = cur.rlim_max;
	fixed->rlim_cur = soft;
	fixed->rlim_max = hard;
	return 1;
}

static int do_prlimit(void **cache, const char *name, const char *alt,
		      pid_t pid, int resource, const struct rlimit *new,
		      struct rlimit *old)
{
	prlimit_fn real = resolve(cache, name, alt);
	struct rlimit fixed;

	if (!real) {
		errno = ENOSYS;
		return -1;
	}
	if (fix_as(real, pid, resource, new, &fixed))
		return real(pid, resource, &fixed, old);
	return real(pid, resource, new, old);
}

static int do_setrlimit(void **cache, const char *name, const char *alt,
			int resource, const struct rlimit *rlim)
{
	static void *pr_cache;
	setrlimit_fn real = resolve(cache, name, alt);
	struct rlimit fixed;

	if (!real) {
		errno = ENOSYS;
		return -1;
	}
	if (resource == RLIMIT_AS && rlim && rlim->rlim_cur < MIN_AS_BYTES) {
		prlimit_fn get = resolve(&pr_cache, "prlimit", "prlimit64");

		if (fix_as(get, 0, resource, rlim, &fixed))
			return real(resource, &fixed);
	}
	return real(resource, rlim);
}

int setrlimit(int resource, const struct rlimit *rlim)
{
	static void *cache;

	return do_setrlimit(&cache, "setrlimit", "setrlimit64", resource, rlim);
}

int setrlimit64(int resource, const struct rlimit *rlim)
{
	static void *cache;

	return do_setrlimit(&cache, "setrlimit64", "setrlimit", resource, rlim);
}

int prlimit(pid_t pid, int resource, const struct rlimit *new_limit,
	    struct rlimit *old_limit)
{
	static void *cache;

	return do_prlimit(&cache, "prlimit", "prlimit64", pid, resource,
			  new_limit, old_limit);
}

int prlimit64(pid_t pid, int resource, const struct rlimit *new_limit,
	      struct rlimit *old_limit)
{
	static void *cache;

	return do_prlimit(&cache, "prlimit64", "prlimit", pid, resource,
			  new_limit, old_limit);
}
