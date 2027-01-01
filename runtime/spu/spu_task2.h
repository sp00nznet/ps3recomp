/* Direct-task backend lifetime services. Lock order: Task2 -> lock-line ->
 * individual Join waiter. Never wait for a task while holding Task2. */
#ifndef PS3_SPU_TASK2_H
#define PS3_SPU_TASK2_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
size_t spu_task2_image_size(const uint8_t* image, size_t available);
void spu_taskset2_lock(void);
void spu_taskset2_unlock(void);
typedef int64_t (*spu_task2_flag_notify)(uint32_t, uint64_t);
int spu_taskset2_register_notify(uint32_t ea, spu_task2_flag_notify notify);
void spu_taskset2_register(uint32_t ea);   /* ports declare and call this one themselves: keep its signature */
int spu_taskset2_known(uint32_t ea);
int spu_taskset2_busy(uint32_t ea, uint32_t task);
int spu_taskset2_release(uint32_t ea);
void spu_taskset2_set_exit(uint32_t ea, uint32_t task, int exited, uint32_t code);
/* Success=1; absent lift=-1, allocation=-2, bad ELF=-3, submission=-4. */
int spu_workload_dispatch_task2(const uint8_t* image, uint32_t size,
                               uint32_t context, uint32_t taskset, uint32_t task);
#ifdef __cplusplus
}
#endif
#endif
