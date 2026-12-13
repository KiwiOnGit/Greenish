/* C entry points between src/host.cpp and the vendored renderer (src/gles_entry.c). */
#ifndef IOS_USER_GLES_ENTRY_H
#define IOS_USER_GLES_ENTRY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct CPUState;
/* One QC_GLES request: gles_args32 is the 32-byte args union of qemu_call_t (gles.h qc_gles_args_t). */
int64_t gles_ios_call(struct CPUState *cpu, const void *gles_args32);
int64_t gles_ios_hello(uint32_t proto, uint64_t name_table);
void gles_ios_set_assume_dirty(bool on);
int gles_ios_writeback(struct CPUState *cpu, uint32_t base);   /* 1+ = surfaces written back */
void gles_ios_set_lazy_flush(bool on);
void gles_ios_set_framebuffer_fetch(bool on);
void gles_ios_mark_written(const void *host, size_t len);
/* A guest IOSurface was written (unlocked for write): bound surface textures compare their memory again. */
void gles_ios_surface_written(void);
void gles_ios_reset(void);
/* A guest task died: queue its address space (the CPUState.opaque of its calls); the next call deletes the native
 * contexts and sharegroups it still owns. Any thread, takes no GL. */
void gles_ios_drop_owner(void *owner);
void gles_ios_dump_stats(void);
void gles_ios_set_trace(bool on);
#ifdef __cplusplus
}
#endif
#endif
