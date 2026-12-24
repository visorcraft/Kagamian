/*
 * face_agent: semantic agent runtime, arbitration, personality profiles,
 * and offline fallback.
 */
#include "face_agent.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "face_proto.h"

static int ci_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int clamp_prio(int p)
{
    if (p < 0) return 0;
    if (p > 100) return 100;
    return p;
}

static uint32_t clamp_ttl(uint32_t ttl_ms)
{
    if (ttl_ms == 0) return 30000u;
    if (ttl_ms < 500u) return 500u;
    if (ttl_ms > 3600000u) return 3600000u;
    return ttl_ms;
}

static int recompute_winner(face_agent_t *ag)
{
    int best = -1;
    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        const face_agent_lease_t *l = &ag->slots[i];
        if (!l->used) continue;
        if (best < 0) {
            best = i;
            continue;
        }
        const face_agent_lease_t *b = &ag->slots[best];
        if (l->priority > b->priority ||
            (l->priority == b->priority && l->seq > b->seq)) {
            best = i;
        }
    }
    ag->active_slot = best;
    return best;
}

void face_agent_init(face_agent_t *ag)
{
    if (ag == NULL) return;
    memset(ag, 0, sizeof(*ag));
    ag->profile = FACE_PROF_COMPANION;
    ag->network_online = true;
    ag->active_slot = -1;
    ag->next_seq = 1u;
}

face_personality_id_t face_agent_profile_from_name(const char *name)
{
    if (ci_eq(name, "companion"))  return FACE_PROF_COMPANION;
    if (ci_eq(name, "playful"))    return FACE_PROF_PLAYFUL;
    if (ci_eq(name, "focused"))    return FACE_PROF_FOCUSED;
    if (ci_eq(name, "zen"))        return FACE_PROF_ZEN;
    if (ci_eq(name, "expressive")) return FACE_PROF_EXPRESSIVE;
    return FACE_PROF_COUNT;
}

const char *face_agent_profile_name(face_personality_id_t id)
{
    switch (id) {
    case FACE_PROF_COMPANION:  return "companion";
    case FACE_PROF_PLAYFUL:    return "playful";
    case FACE_PROF_FOCUSED:    return "focused";
    case FACE_PROF_ZEN:        return "zen";
    case FACE_PROF_EXPRESSIVE: return "expressive";
    default:                   return "companion";
    }
}

int face_agent_set_profile(face_agent_t *ag, face_personality_id_t id)
{
    if (ag == NULL || (int)id < 0 || id >= FACE_PROF_COUNT) {
        return -1;
    }
    ag->profile = id;
    return 0;
}

face_activity_id_t face_agent_activity_from_name(const char *name)
{
    if (ci_eq(name, "idle") || ci_eq(name, "none") || ci_eq(name, "clear")) return FACE_ACT_IDLE;
    if (ci_eq(name, "listening") || ci_eq(name, "listen")) return FACE_ACT_LISTENING;
    if (ci_eq(name, "thinking") || ci_eq(name, "think")) return FACE_ACT_THINKING;
    if (ci_eq(name, "working") || ci_eq(name, "coding") || ci_eq(name, "busy")) return FACE_ACT_WORKING;
    if (ci_eq(name, "speaking") || ci_eq(name, "talk") || ci_eq(name, "talking")) return FACE_ACT_SPEAKING;
    if (ci_eq(name, "waiting") || ci_eq(name, "needs_input") || ci_eq(name, "confirm")) return FACE_ACT_WAITING;
    if (ci_eq(name, "success") || ci_eq(name, "celebrating") || ci_eq(name, "done")) return FACE_ACT_SUCCESS;
    if (ci_eq(name, "warning") || ci_eq(name, "warn")) return FACE_ACT_WARNING;
    if (ci_eq(name, "error") || ci_eq(name, "blocked") || ci_eq(name, "failed")) return FACE_ACT_ERROR;
    if (ci_eq(name, "sleeping") || ci_eq(name, "away")) return FACE_ACT_SLEEPING;
    return FACE_ACT_COUNT;
}

const char *face_agent_activity_name(face_activity_id_t id)
{
    switch (id) {
    case FACE_ACT_IDLE:      return "idle";
    case FACE_ACT_LISTENING: return "listening";
    case FACE_ACT_THINKING:  return "thinking";
    case FACE_ACT_WORKING:   return "working";
    case FACE_ACT_SPEAKING:  return "speaking";
    case FACE_ACT_WAITING:   return "waiting";
    case FACE_ACT_SUCCESS:   return "success";
    case FACE_ACT_WARNING:   return "warning";
    case FACE_ACT_ERROR:     return "error";
    case FACE_ACT_SLEEPING:  return "sleeping";
    default:                 return "idle";
    }
}

static int find_slot(const face_agent_t *ag, const char *source)
{
    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        if (ag->slots[i].used && strcmp(ag->slots[i].source, source) == 0) {
            return i;
        }
    }
    return -1;
}

static int alloc_slot(face_agent_t *ag, const char *source)
{
    int idx = find_slot(ag, source);
    if (idx >= 0) return idx;
    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        if (!ag->slots[i].used) return i;
    }
    /* Evict lowest-priority, then oldest sequence. */
    int victim = 0;
    for (int i = 1; i < FACE_AGENT_MAX_SLOTS; i++) {
        if (ag->slots[i].priority < ag->slots[victim].priority ||
            (ag->slots[i].priority == ag->slots[victim].priority &&
             ag->slots[i].seq < ag->slots[victim].seq)) {
            victim = i;
        }
    }
    return victim;
}

int face_agent_set_activity(face_agent_t *ag, const char *source,
                            face_activity_id_t act, const char *detail,
                            int priority, uint32_t ttl_ms,
                            bool *applied_out, char *preempted_by, size_t cap)
{
    if (applied_out) *applied_out = false;
    if (preempted_by && cap > 0) preempted_by[0] = '\0';
    if (ag == NULL || (int)act < 0 || act >= FACE_ACT_COUNT) {
        return -1;
    }
    const char *src = (source != NULL && source[0] != '\0') ? source : "default";

    if (act == FACE_ACT_IDLE || ttl_ms == 0) {
        (void)face_agent_release(ag, src);
        if (applied_out) *applied_out = true;
        return 0;
    }

    const int idx = alloc_slot(ag, src);
    face_agent_lease_t *l = &ag->slots[idx];
    l->used = true;
    snprintf(l->source, sizeof(l->source), "%s", src);
    l->activity = act;
    snprintf(l->detail, sizeof(l->detail), "%s", detail ? detail : "");
    l->priority = clamp_prio(priority);
    l->ttl_ms = clamp_ttl(ttl_ms);
    l->remaining_ms = l->ttl_ms;
    l->seq = ag->next_seq++;

    const int winner = recompute_winner(ag);
    const bool applied = (winner == idx);
    if (applied_out) *applied_out = applied;
    if (!applied && winner >= 0 && preempted_by && cap > 0) {
        snprintf(preempted_by, cap, "%s", ag->slots[winner].source);
    }
    return 0;
}

bool face_agent_try_perform(face_agent_t *ag, const char *source,
                            int priority, uint32_t ttl_ms,
                            char *preempted_by, size_t cap)
{
    if (preempted_by && cap > 0) preempted_by[0] = '\0';
    if (ag == NULL) return false;
    const char *src = (source != NULL && source[0] != '\0') ? source : "mcp";
    const int prio = clamp_prio(priority);
    const int winner = recompute_winner(ag);
    if (winner >= 0) {
        const face_agent_lease_t *w = &ag->slots[winner];
        if (strcmp(w->source, src) != 0 && w->priority > prio) {
            if (preempted_by && cap > 0) {
                snprintf(preempted_by, cap, "%s", w->source);
            }
            return false;
        }
    }
    bool applied = false;
    (void)face_agent_set_activity(ag, src, FACE_ACT_WORKING, "", prio,
                                  ttl_ms ? ttl_ms : 5000u, &applied,
                                  preempted_by, cap);
    return applied;
}

bool face_agent_release(face_agent_t *ag, const char *source)
{
    if (ag == NULL || source == NULL) return false;
    const int idx = find_slot(ag, source);
    if (idx < 0) return false;
    memset(&ag->slots[idx], 0, sizeof(ag->slots[idx]));
    recompute_winner(ag);
    return true;
}

void face_agent_clear_all(face_agent_t *ag)
{
    if (ag == NULL) return;
    memset(ag->slots, 0, sizeof(ag->slots));
    ag->active_slot = -1;
}

int face_agent_set_network(face_agent_t *ag, bool online)
{
    if (ag == NULL) return 0;
    ag->network_online = online;
    if (online) {
        ag->offline_ms = 0;
        if (ag->offline_active) {
            ag->offline_active = false;
            return 2;
        }
    }
    return 0;
}

int face_agent_tick(face_agent_t *ag, uint32_t dt_ms, bool *winner_changed)
{
    if (winner_changed) *winner_changed = false;
    if (ag == NULL) return 0;

    int prev_slot = ag->active_slot;
    uint32_t prev_seq = (prev_slot >= 0 && ag->slots[prev_slot].used) ? ag->slots[prev_slot].seq : 0u;
    face_activity_id_t prev_act = (prev_slot >= 0 && ag->slots[prev_slot].used)
                                      ? ag->slots[prev_slot].activity
                                      : FACE_ACT_IDLE;

    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        face_agent_lease_t *l = &ag->slots[i];
        if (!l->used) continue;
        if (dt_ms >= l->remaining_ms) {
            memset(l, 0, sizeof(*l));
        } else {
            l->remaining_ms -= dt_ms;
        }
    }

    int net_ev = 0;
    if (!ag->network_online) {
        if (!ag->offline_active) {
            ag->offline_ms += dt_ms;
            if (ag->offline_ms >= 5000u) {
                ag->offline_active = true;
                face_agent_clear_all(ag);
                net_ev = 1;
            }
        }
    } else {
        ag->offline_ms = 0;
    }

    const int new_slot = recompute_winner(ag);
    const uint32_t new_seq = (new_slot >= 0) ? ag->slots[new_slot].seq : 0u;
    const face_activity_id_t new_act = (new_slot >= 0) ? ag->slots[new_slot].activity : FACE_ACT_IDLE;
    if (winner_changed && (new_slot != prev_slot || new_seq != prev_seq || new_act != prev_act)) {
        *winner_changed = true;
    }
    return net_ev;
}

bool face_agent_active(const face_agent_t *ag, face_agent_lease_t *out)
{
    if (ag == NULL || ag->active_slot < 0 || !ag->slots[ag->active_slot].used) {
        return false;
    }
    if (out != NULL) {
        *out = ag->slots[ag->active_slot];
    }
    return true;
}

void face_agent_resolve_plan(const face_agent_t *ag, face_agent_render_plan_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->mood = "neutral";
    out->expr = "neutral";
    out->anim = NULL;
    out->intensity = 0.85f;
    out->hold_ms = 0u;

    if (ag == NULL) return;

    const bool playful = (ag->profile == FACE_PROF_PLAYFUL);
    const bool focused = (ag->profile == FACE_PROF_FOCUSED);
    const bool zen = (ag->profile == FACE_PROF_ZEN);
    const bool exprsv = (ag->profile == FACE_PROF_EXPRESSIVE);

    if (ag->offline_active) {
        out->mood = zen ? "sleepy" : "curious";
        out->expr = zen ? "sleepy" : "confused";
        out->intensity = zen ? 0.65f : 0.75f;
        out->hold_ms = 2500u;
        return;
    }

    if (ag->active_slot < 0 || !ag->slots[ag->active_slot].used) {
        if (playful) out->mood = "happy";
        else if (zen) out->mood = "neutral";
        else out->mood = "neutral";
        out->expr = out->mood;
        out->intensity = playful ? 0.55f : 0.70f;
        return;
    }

    const face_agent_lease_t *l = &ag->slots[ag->active_slot];
    if (l->detail[0] != '\0') {
        out->has_detail = true;
        snprintf(out->detail, sizeof(out->detail), "%s", l->detail);
    }
    out->hold_ms = l->remaining_ms;
    out->intensity = focused ? 0.65f : (zen ? 0.55f : (exprsv ? 1.0f : 0.85f));

    switch (l->activity) {
    case FACE_ACT_LISTENING:
        out->mood = "curious";
        out->expr = "curious";
        out->anim = exprsv ? "nod" : NULL;
        break;
    case FACE_ACT_THINKING:
        out->mood = "thinking";
        out->expr = "thinking";
        out->anim = (playful || exprsv) ? "scan" : NULL;
        break;
    case FACE_ACT_WORKING:
        out->mood = focused ? "thinking" : "curious";
        out->expr = focused ? "thinking" : "curious";
        break;
    case FACE_ACT_SPEAKING:
        out->mood = playful ? "happy" : "neutral";
        out->expr = playful ? "joy" : "happy";
        break;
    case FACE_ACT_WAITING:
        out->mood = "curious";
        out->expr = playful ? "mischievous" : "curious";
        out->anim = focused ? NULL : "nod";
        break;
    case FACE_ACT_SUCCESS:
        out->mood = playful ? "joy" : "happy";
        out->expr = (playful || exprsv) ? "starstruck" : "happy";
        out->anim = (focused || zen) ? NULL : "celebrate";
        break;
    case FACE_ACT_WARNING:
        out->mood = "confused";
        out->expr = "confused";
        out->anim = exprsv ? "shake" : NULL;
        break;
    case FACE_ACT_ERROR:
        out->mood = "sad";
        out->expr = exprsv ? "crying" : (focused ? "unamused" : "sad");
        out->anim = (zen || focused) ? NULL : "shake";
        break;
    case FACE_ACT_SLEEPING:
        out->mood = "sleepy";
        out->expr = "sleepy";
        out->anim = zen ? NULL : "sleepy_nod";
        break;
    default:
        out->mood = "neutral";
        out->expr = "neutral";
        break;
    }
}

int face_agent_status_json(const face_agent_t *ag, char *out, size_t cap)
{
    if (ag == NULL || out == NULL || cap < 64) return -1;
    int lease_count = 0;
    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        if (ag->slots[i].used) lease_count++;
    }
    const face_agent_lease_t *w = (ag->active_slot >= 0 && ag->slots[ag->active_slot].used)
                                      ? &ag->slots[ag->active_slot]
                                      : NULL;
    char esc_src[80] = { 0 };
    if (w != NULL) {
        face_proto_json_escape(esc_src, sizeof(esc_src), w->source);
    }
    int off = snprintf(out, cap,
                       "{\"profile\":\"%s\",\"offline\":%s"
                       ",\"active_source\":\"%s\",\"active_activity\":\"%s\""
                       ",\"active_priority\":%d,\"lease_count\":%d,\"leases\":[",
                       face_agent_profile_name(ag->profile),
                       ag->offline_active ? "true" : "false",
                       esc_src,
                       w ? face_agent_activity_name(w->activity) : "idle",
                       w ? w->priority : 0,
                       lease_count);
    if (off < 0 || (size_t)off >= cap) return -1;

    bool first = true;
    for (int i = 0; i < FACE_AGENT_MAX_SLOTS; i++) {
        const face_agent_lease_t *l = &ag->slots[i];
        if (!l->used) continue;
        char ls[80], ld[192];
        face_proto_json_escape(ls, sizeof(ls), l->source);
        face_proto_json_escape(ld, sizeof(ld), l->detail);
        const int n = snprintf(out + off, cap - (size_t)off,
                               "%s{\"source\":\"%s\",\"activity\":\"%s\",\"priority\":%d"
                               ",\"remaining_ms\":%u,\"detail\":\"%s\"}",
                               first ? "" : ",", ls, face_agent_activity_name(l->activity),
                               l->priority, (unsigned)l->remaining_ms, ld);
        if (n < 0 || (size_t)(off + n) >= cap) return -1;
        off += n;
        first = false;
    }
    const int end = snprintf(out + off, cap - (size_t)off, "]}");
    if (end < 0 || (size_t)(off + end) >= cap) return -1;
    return off + end;
}
