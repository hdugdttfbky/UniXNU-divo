/* Shared kernel/daemon ABI. Fixed-width fields; no pointers. */
#ifndef DIVO_DEBUG_ABI_H
#define DIVO_DEBUG_ABI_H
#include <sys/ioccom.h>
#include <stdint.h>
struct divo_shell_state { uint32_t active, generation, columns, rows; };
#define DIVO_SHELL_STATE _IOR('G', 1, struct divo_shell_state)
#define DIVO_SHELL_END _IO('G', 2)
#define DIVO_SHELL_ESCAPE 0x1d
#define DIVO_SHELL_BEGIN "\r\nDIVO SHELL BEGIN\r\n"
#define DIVO_SHELL_FINISH "\r\nDIVO SHELL END\r\n"
#endif
