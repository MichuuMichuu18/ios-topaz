/*
 * /usr/libexec/backboardd (topaz, private build): launchd does not pass
 * DYLD_* variables from a job to a system daemon, so this stands in for the
 * window server: it adds our loader to DYLD_INSERT_LIBRARIES and execs the
 * real one (/usr/libexec/real/backboardd: same name, same pid, same Mach
 * services launchd prepared).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define REAL "/usr/libexec/real/backboardd"
#define LOADER "/topaz/lib/libtopaz-inject.dylib"
#define ENVFILE "/topaz/backboardd.env"      /* KEY=VALUE lines (tests: FD_MESA_DEBUG=sysmem ...) */

static int
bootarg_has(const char *args, const char *token)
{
	size_t tlen = strlen(token);

	for (const char *p = args; *p != '\0'; ) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		size_t len = strcspn(p, " \t");
		if (len == tlen && memcmp(p, token, tlen) == 0) {
			return 1;
		}
		p += len;
	}
	return 0;
}

static void
append_insert_library(const char *path)
{
	const char *existing = getenv("DYLD_INSERT_LIBRARIES");
	size_t plen = strlen(path);

	if (existing == NULL || existing[0] == '\0') {
		setenv("DYLD_INSERT_LIBRARIES", path, 1);
		return;
	}
	for (const char *p = existing; *p != '\0'; ) {
		size_t len = strcspn(p, ":");
		if (len == plen && memcmp(p, path, plen) == 0) {
			return;
		}
		p += len + (p[len] == ':');
	}
	size_t elen = strlen(existing);
	size_t total = elen + 1 + plen + 1;
	char *buf = malloc(total);
	if (buf != NULL) {
		snprintf(buf, total, "%s:%s", existing, path);
		setenv("DYLD_INSERT_LIBRARIES", buf, 1);
		free(buf);
	}
}

int
main(int argc, char *argv[])
{
	char bootargs[1024] = "";
	size_t blen = sizeof(bootargs) - 1;

	if (access(LOADER, R_OK) == 0) {
		append_insert_library(LOADER);
	}
	(void)sysctlbyname("kern.bootargs", bootargs, &blen, NULL, 0);
	/* only with boot-arg bbdenv=1: a RAM-booted test, the normal boot stays as it is */
	FILE *f = bootarg_has(bootargs, "bbdenv=1") ? fopen(ENVFILE, "r") : NULL;
	if (f != NULL) {
		char line[256];
		while (fgets(line, sizeof(line), f) != NULL) {
			size_t len = strcspn(line, "\r\n");
			line[len] = '\0';
			char *eq = strchr(line, '=');
			if (eq != NULL && line[0] != '#' && eq != line) {
				*eq = '\0';
				setenv(line, eq + 1, 1);
			}
		}
		fclose(f);
	}
	if (argc > 0) {
		argv[0] = (char *)REAL;
	}
	execv(REAL, argv);
	fprintf(stderr, "bbd_wrap: execv(%s) failed: %s\n", REAL, strerror(errno));
	return 127;
}
