// There is no compute path for the backgrounds here: without a GPU the CPU composes them.
#include <stddef.h>
#include <stdint.h>

#define GPU_OFF 3

uint64_t rt_media_gpu_open(void) { return 0; }
void rt_media_gpu_close(uint64_t handle) { (void)handle; }
uint64_t rt_media_gpu_describe(uint64_t handle, uint8_t *out, size_t out_len) {
    (void)handle, (void)out, (void)out_len;
    return 0;
}
void rt_media_gpu_mark_failed(uint64_t handle) { (void)handle; }
int32_t rt_media_gpu_compose(uint64_t handle, uint64_t picture, const uint32_t *sizes, size_t sizes_len, const float *numbers, size_t numbers_len,
                             const float *coefficients, size_t coefficients_len, const float *prior, size_t prior_len,
                             const uint8_t *back_y, size_t back_y_len, const uint8_t *back_u, size_t back_u_len, const uint8_t *back_v, size_t back_v_len,
                             const float *soft_y, size_t soft_y_len, const float *soft_u, size_t soft_u_len, const float *soft_v, size_t soft_v_len,
                             uint8_t *y, size_t y_len, uint8_t *u, size_t u_len, uint8_t *v, size_t v_len) {
    (void)handle, (void)picture, (void)sizes, (void)sizes_len, (void)numbers, (void)numbers_len, (void)coefficients, (void)coefficients_len, (void)prior, (void)prior_len;
    (void)back_y, (void)back_y_len, (void)back_u, (void)back_u_len, (void)back_v, (void)back_v_len, (void)soft_y, (void)soft_y_len, (void)soft_u, (void)soft_u_len;
    (void)soft_v, (void)soft_v_len, (void)y, (void)y_len, (void)u, (void)u_len, (void)v, (void)v_len;
    return GPU_OFF;
}
