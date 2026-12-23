// No jumping back on a crash: a program that crashes ends, and the page says so.
#pragma once
typedef int jmp_buf[1];
typedef int sigjmp_buf[1];
#define setjmp(b) ((void)(b), 0)
#define sigsetjmp(b, s) ((void)(b), (void)(s), 0)
#define longjmp(b, v) __builtin_trap()
#define siglongjmp(b, v) __builtin_trap()
