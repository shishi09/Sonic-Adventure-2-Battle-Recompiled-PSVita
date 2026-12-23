// The functions of web_posix.h's world that are too big for a header (see there).
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int gethostname(char* name, size_t len) { return snprintf(name, len, "web"), 0; }
int posix_madvise(void* p, size_t n, int advice) { return (void)p, (void)n, (void)advice, 0; }
struct passwd;
int getpwuid_r(unsigned uid, struct passwd* p, char* b, size_t n, struct passwd** r) { return (void)uid, (void)p, (void)b, (void)n, *r = 0, 0; }
int getpwnam_r(const char* name, struct passwd* p, char* b, size_t n, struct passwd** r) { return (void)name, (void)p, (void)b, (void)n, *r = 0, 0; }

static void say(const char* f, va_list a, int err) {
    if (f) vfprintf(stderr, f, a);
    if (err) fprintf(stderr, "%s%s", f ? ": " : "", strerror(err));
    fputc('\n', stderr);
}
void vwarn(const char* f, va_list a) { say(f, a, errno); }
void vwarnx(const char* f, va_list a) { say(f, a, 0); }
_Noreturn void verr(int c, const char* f, va_list a) { say(f, a, errno); exit(c); }
_Noreturn void verrx(int c, const char* f, va_list a) { say(f, a, 0); exit(c); }
void warn(const char* f, ...) { va_list a; va_start(a, f); vwarn(f, a); va_end(a); }
void warnx(const char* f, ...) { va_list a; va_start(a, f); vwarnx(f, a); va_end(a); }
_Noreturn void err(int c, const char* f, ...) { va_list a; va_start(a, f); verr(c, f, a); }
_Noreturn void errx(int c, const char* f, ...) { va_list a; va_start(a, f); verrx(c, f, a); }
