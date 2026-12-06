/* XeGfx: FreeBSD's cdefs.h. __GLOBL emits ".globl" for linker-set bounds (set_pcpu) that do not exist on Mach-O. */
#include_next <sys/cdefs.h>
#undef __GLOBL
#define __GLOBL(sym)
/* LAB (MACOSVM): stable/15 systm.h uses __read_frequently/__exclusive_cache_line via
 * __section(".data...."), an ELF section specifier clang rejects for Mach-O. Neutralize
 * __section here so later FreeBSD headers (systm.h) compile; linker-set sections that
 * Mach-O does need are emitted by the shim's linker_set.h wrapper. */
#undef __section
#define __section(x)
