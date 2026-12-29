/* Audit-only pre-consumption gates. NULL observer preserves the normal engine.
 * Register only on the graphics owner. Denied observations must terminate via
 * the existing mode9 probe; this API supplies no guard or completion admission. */
#ifndef RSX_VK_ENGINE_OBSERVER_H
#define RSX_VK_ENGINE_OBSERVER_H
#include <stdint.h>
enum rsx_vkb_engine_operation {
    VKB_OBS_GUEST_POINTER = 1, VKB_OBS_COLOUR_RESOURCE, VKB_OBS_DEPTH_RESOURCE,
    VKB_OBS_DEPTH_SNAPSHOT, VKB_OBS_DEPTH_AS_COLOUR, VKB_OBS_DEPTH_TO_GUEST,
    VKB_OBS_DEPTH_BOUNDS, VKB_OBS_FRAGMENT_VIEW, VKB_OBS_VERTEX_VIEW,
    VKB_OBS_TEXTURE_CACHE, VKB_OBS_DEPTH_DUMP, VKB_OBS_DRAW, VKB_OBS_CLEAR,
    VKB_OBS_PRESENT,
};
typedef void (*rsx_vkb_engine_observer_fn)(uint32_t operation, uint32_t location,
                                         uint32_t offset, uint64_t span);
#ifdef __cplusplus
extern "C" {
#endif
void rsx_draw_engine_bridge_set_access_observer(rsx_vkb_engine_observer_fn fn);
/* Test-only driver of real internal engine entry points; no fake backend.
 * Texture-cache operation can be called before arming to seed/verify a hit. */
uint32_t rsx_draw_engine_bridge_exercise_observer(uint32_t operation);
#ifdef __cplusplus
}
#endif
#endif
