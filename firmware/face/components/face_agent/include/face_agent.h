/*
 * face_agent: semantic agent runtime, multi-agent priority arbitration with
 * TTL expiry, personality profiles, and graceful offline fallback.
 *
 * Pure C99, portable to host tests and ESP-IDF firmware.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_AGENT_MAX_SLOTS 8

typedef enum {
    FACE_PROF_COMPANION = 0,
    FACE_PROF_PLAYFUL,
    FACE_PROF_FOCUSED,
    FACE_PROF_ZEN,
    FACE_PROF_EXPRESSIVE,
    FACE_PROF_COUNT
} face_personality_id_t;

typedef enum {
    FACE_ACT_IDLE = 0,
    FACE_ACT_LISTENING,
    FACE_ACT_THINKING,
    FACE_ACT_WORKING,
    FACE_ACT_SPEAKING,
    FACE_ACT_WAITING,
    FACE_ACT_SUCCESS,
    FACE_ACT_WARNING,
    FACE_ACT_ERROR,
    FACE_ACT_SLEEPING,
    FACE_ACT_COUNT
} face_activity_id_t;

typedef struct {
    bool used;
    char source[32];
    face_activity_id_t activity;
    char detail[128];
    int priority;
    uint32_t ttl_ms;
    uint32_t remaining_ms;
    uint32_t seq;
} face_agent_lease_t;

typedef struct {
    const char *mood;
    const char *expr;
    const char *anim;
    float intensity;
    uint32_t hold_ms;
    bool has_detail;
    char detail[128];
} face_agent_render_plan_t;

typedef struct {
    face_agent_lease_t slots[FACE_AGENT_MAX_SLOTS];
    face_personality_id_t profile;
    bool network_online;
    uint32_t offline_ms;
    bool offline_active;
    int active_slot; /* -1 when idle */
    uint32_t next_seq;
} face_agent_t;

void face_agent_init(face_agent_t *ag);

face_personality_id_t face_agent_profile_from_name(const char *name);
const char *face_agent_profile_name(face_personality_id_t id);
int face_agent_set_profile(face_agent_t *ag, face_personality_id_t id);

face_activity_id_t face_agent_activity_from_name(const char *name);
const char *face_agent_activity_name(face_activity_id_t id);

int face_agent_set_activity(face_agent_t *ag, const char *source,
                            face_activity_id_t act, const char *detail,
                            int priority, uint32_t ttl_ms,
                            bool *applied_out, char *preempted_by, size_t cap);

bool face_agent_try_perform(face_agent_t *ag, const char *source,
                            int priority, uint32_t ttl_ms,
                            char *preempted_by, size_t cap);

bool face_agent_release(face_agent_t *ag, const char *source);
void face_agent_clear_all(face_agent_t *ag);

/* Returns 2 when recovering online from offline_active, else 0. */
int face_agent_set_network(face_agent_t *ag, bool online);

/* Advances TTLs and offline timer. Returns 1 when crossing into offline_active,
 * else 0. Sets *winner_changed if the winning lease or active state changed. */
int face_agent_tick(face_agent_t *ag, uint32_t dt_ms, bool *winner_changed);

bool face_agent_active(const face_agent_t *ag, face_agent_lease_t *out);
void face_agent_resolve_plan(const face_agent_t *ag, face_agent_render_plan_t *out);
int face_agent_status_json(const face_agent_t *ag, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
