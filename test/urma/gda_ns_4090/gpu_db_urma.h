/* URMA loopback helpers for gpu_db_probe (compiled with gcc, not nvcc). */
#ifndef GDA_NS_4090_GPU_DB_URMA_H
#define GDA_NS_4090_GPU_DB_URMA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gpu_db_urma;

/* Create URMA loopback jetty; returns NULL on failure. */
struct gpu_db_urma *gpu_db_urma_open(const char *dev, uint32_t eid);

/* Doorbell mmap page (page-aligned) and byte offset of the DB register. */
int gpu_db_urma_doorbell(struct gpu_db_urma *u, size_t page_size,
			 void **page_out, uintptr_t *reg_off_out);

void gpu_db_urma_close(struct gpu_db_urma *u);

#ifdef __cplusplus
}
#endif

#endif
