// What programs written for Unix expect and WebAssembly (WASI) doesn't have: other processes, signals,
// users, file locks. The calls exist and fail (or do nothing), so clang and the GNU linker build unchanged.
#ifndef WEB_POSIX_H
#define WEB_POSIX_H
#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
#define WEB_NOSYS(ret) { errno = ENOSYS; return ret; }

// unistd.h
static inline int dup(int a) { (void)a; WEB_NOSYS(-1) }
static inline int dup2(int a, int b) { (void)a; (void)b; WEB_NOSYS(-1) }
static inline int pipe(int* a) { (void)a; WEB_NOSYS(-1) }
static inline pid_t fork(void) WEB_NOSYS(-1)
#ifndef vfork
static inline pid_t vfork(void) WEB_NOSYS(-1)
#endif
static inline int execv(const char* a, char* const* b) { (void)a; (void)b; WEB_NOSYS(-1) }
static inline int execvp(const char* a, char* const* b) { (void)a; (void)b; WEB_NOSYS(-1) }
static inline int execve(const char* a, char* const* b, char* const* c) { (void)a; (void)b; (void)c; WEB_NOSYS(-1) }
static inline pid_t setsid(void) WEB_NOSYS(-1)
static inline pid_t getsid(pid_t a) { (void)a; return 1; }
static inline uid_t getuid(void) { return 0; }
static inline uid_t geteuid(void) { return 0; }
static inline gid_t getgid(void) { return 0; }
static inline gid_t getegid(void) { return 0; }
static inline pid_t getppid(void) { return 1; }
static inline int fchown(int a, uid_t b, gid_t c) { (void)a; (void)b; (void)c; return 0; }
static inline int chown(const char* a, uid_t b, gid_t c) { (void)a; (void)b; (void)c; return 0; }
static inline unsigned alarm(unsigned a) { (void)a; return 0; }

// stdlib.h: a name nothing else uses (one program at a time in its own folder)
static inline char* mktemp(char* a) {
    static unsigned n;
    char* e = a + __builtin_strlen(a);
    unsigned v = ++n;
    for (int i = 0; i < 6 && e > a && e[-1] == 'X'; i++, v /= 10) *--e = (char)('0' + v % 10);
    return a;
}

// sys/stat.h
static inline mode_t umask(mode_t a) { (void)a; return 022; }

// signal.h
#include <__typedef_sigset_t.h>
typedef struct { int si_signo, si_errno, si_code, si_pid, si_uid, si_status; void* si_addr; } siginfo_t;
struct sigaction {
    union { void (*sa_handler)(int); void (*sa_sigaction)(int, siginfo_t*, void*); };
    sigset_t sa_mask;
    int sa_flags;
};
typedef struct { void* ss_sp; int ss_flags; size_t ss_size; } stack_t;
#define SA_NODEFER 1
#define SA_RESETHAND 2
#define SA_ONSTACK 4
#define SA_SIGINFO 8
#define SA_RESTART 16
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#define SI_USER 0
static inline int sigaction(int a, const struct sigaction* b, struct sigaction* c) {
    (void)a; (void)b;
    if (c) __builtin_memset(c, 0, sizeof *c);
    return 0;
}
static inline int sigaltstack(const stack_t* a, stack_t* b) { (void)a; (void)b; return -1; }
static inline int sigemptyset(sigset_t* a) { *a = 0; return 0; }
static inline int sigfillset(sigset_t* a) { *a = (sigset_t)-1; return 0; }
static inline int sigaddset(sigset_t* a, int b) { (void)a; (void)b; return 0; }
static inline int sigprocmask(int a, const sigset_t* b, sigset_t* c) { (void)a; (void)b; (void)c; return 0; }
static inline int pthread_sigmask(int a, const sigset_t* b, sigset_t* c) { (void)a; (void)b; (void)c; return 0; }
static inline int kill(pid_t a, int b) { (void)a; (void)b; WEB_NOSYS(-1) }

// sys/resource.h
typedef unsigned long long rlim_t;
struct rlimit { rlim_t rlim_cur, rlim_max; };
#define RLIM_INFINITY (~0ULL)
#define RLIMIT_CPU 0
#define RLIMIT_DATA 2
#define RLIMIT_STACK 3
#define RLIMIT_CORE 4
#define RLIMIT_RSS 5
#define RLIMIT_NOFILE 7
#define RLIMIT_AS 9
static inline int getrlimit(int a, struct rlimit* b) { (void)a; b->rlim_cur = b->rlim_max = RLIM_INFINITY; return 0; }
static inline int setrlimit(int a, const struct rlimit* b) { (void)a; (void)b; return 0; }

// sys/wait.h
struct rusage;
#define ru_maxrss ru_utime.tv_sec  // (not counted)
#define WNOHANG 1
#define WUNTRACED 2
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0)
#define WTERMSIG(s) ((s) & 0x7f)
#define WIFSTOPPED(s) 0
#define WSTOPSIG(s) 0
#define WCOREDUMP(s) 0
static inline pid_t wait4(pid_t a, int* b, int c, struct rusage* d) { (void)a; (void)b; (void)c; (void)d; errno = ECHILD; return -1; }
static inline pid_t wait(int* a) { (void)a; errno = ECHILD; return -1; }
static inline pid_t waitpid(pid_t a, int* b, int c) { (void)a; (void)b; (void)c; errno = ECHILD; return -1; }

// fcntl.h: locks always succeed, one program at a time sees its files
#define F_GETLK 5
#define F_SETLK 6
#define F_SETLKW 7
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2
#define F_DUPFD_CLOEXEC 1030

// dlfcn.h
typedef struct { const char* dli_fname; void* dli_fbase; const char* dli_sname; void* dli_saddr; } Dl_info;
static inline int dladdr(const void* a, Dl_info* b) { (void)a; (void)b; return 0; }

// sys/ioctl.h
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGWINSZ 0x5413
#ifdef __cplusplus
}
#endif
#endif
