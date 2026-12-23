// SPDX-License-Identifier: GPL-2.0-or-later
// Local libSceNpManager registration. The title ID is fixed-width, followed
// by three guest padding bytes. The offline runner consumes no title secret.
static int32_t np_set_title_id(const void *title, const void *secret)
{
    if (!guest_readable((uintptr_t)title, 16) || !guest_readable((uintptr_t)secret, 128))
        return (int32_t)0x80550003;
    pthread_mutex_lock(&np_policy_lock);
    memcpy(active->np_title_id, title, sizeof(active->np_title_id));
    active->np_title_id_set = 1;
    pthread_mutex_unlock(&np_policy_lock);
    return 0;
}

typedef struct {
    uint64_t pool_size, reserved;
    int32_t priority;
    uint32_t padding;
    uint64_t stack_size, size, ssl_pool_size;
} NpMatchingInit;
_Static_assert(sizeof(NpMatchingInit) == 48 && offsetof(NpMatchingInit, size) == 32,
               "OrbisNpMatching2InitializeParameter");

static int32_t np_matching_init(const void *param)
{
    pthread_mutex_lock(&np_policy_lock);
    int32_t result = (int32_t)0x80550c02; // Already initialized.
    if (!active->np_matching.initialized) {
        NpMatchingInit config = {0};
        result = (int32_t)0x80550c0a; // Invalid argument.
        if (guest_readable((uintptr_t)param, 40)) {
            memcpy(&config, param, 40);
            if ((config.size == 40 || config.size == 48) && guest_readable((uintptr_t)param, config.size)) {
                if (config.size == 48) memcpy(&config, param, sizeof(config));
                active->np_matching.pool_size = config.pool_size;
                active->np_matching.stack_size = config.stack_size;
                active->np_matching.ssl_pool_size = config.ssl_pool_size;
                active->np_matching.priority = config.priority;
                active->np_matching.initialized = 1;
                result = 0;
            }
        }
    }
    pthread_mutex_unlock(&np_policy_lock);
    return result;
}

static int32_t np_matching_term(void)
{
    pthread_mutex_lock(&np_policy_lock);
    int32_t result = (int32_t)0x80550c03; // Not initialized.
    if (active->np_matching.initialized) {
        memset(&active->np_matching, 0, sizeof(active->np_matching));
        result = 0;
    }
    pthread_mutex_unlock(&np_policy_lock);
    return result;
}

static int32_t netctl_register_callback(uintptr_t function, uintptr_t userdata, void *out_id)
{
    if (!guest_readable(function, 1) || !guest_readable((uintptr_t)out_id, sizeof(int32_t)))
        return (int32_t)0x80412107;
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80412103; // Callback slots exhausted.
    for (int32_t i = 0; i < 8; ++i) {
        if (active->netctl_callbacks[i].function) continue;
        active->netctl_callbacks[i] = (BbSwitchGuestCallback){function, userdata};
        memcpy(out_id, &i, sizeof(i));
        result = 0;
        break;
    }
    pthread_mutex_unlock(&net_lock);
    if (!result) note_write(out_id, sizeof(int32_t));
    return result;
}

static int32_t netctl_unregister_callback(int32_t id)
{
    if (id < 0 || id >= 8) return (int32_t)0x80412105;
    pthread_mutex_lock(&net_lock);
    int32_t result = (int32_t)0x80412104;
    if (active->netctl_callbacks[id].function) {
        active->netctl_callbacks[id] = (BbSwitchGuestCallback){0};
        result = 0;
    }
    pthread_mutex_unlock(&net_lock);
    return result;
}

static int32_t netctl_get_state(void *out)
{
    if (!guest_readable((uintptr_t)out, sizeof(int32_t))) return (int32_t)0x80412107;
    const int32_t disconnected = 0;
    memcpy(out, &disconnected, sizeof(disconnected));
    note_write(out, sizeof(disconnected));
    return 0;
}

static int32_t np_register_state_callback(uintptr_t function, uintptr_t userdata)
{
    if (!guest_readable(function, 1)) return (int32_t)0x80550003;
    pthread_mutex_lock(&np_policy_lock);
    int32_t result = (int32_t)0x80550008;
    if (!active->np_state_callback.function) {
        active->np_state_callback = (BbSwitchGuestCallback){function, userdata};
        result = 0;
    }
    pthread_mutex_unlock(&np_policy_lock);
    return result;
}

static int32_t np_unregister_state_callback(void)
{
    pthread_mutex_lock(&np_policy_lock);
    int32_t result = active->np_state_callback.function ? 0 : (int32_t)0x80550009;
    active->np_state_callback = (BbSwitchGuestCallback){0};
    pthread_mutex_unlock(&np_policy_lock);
    return result;
}

static void np_register_presence_callback(uintptr_t function, uintptr_t userdata)
{
    if (function && !guest_readable(function, 1)) return;
    pthread_mutex_lock(&np_policy_lock);
    active->np_presence_callback = (BbSwitchGuestCallback){function, userdata};
    pthread_mutex_unlock(&np_policy_lock);
}

static int32_t np_get_state(int32_t user, void *out)
{
    if (user == -1 || !guest_readable((uintptr_t)out, sizeof(int32_t))) return (int32_t)0x80550003;
    const int32_t signed_out = 1;
    memcpy(out, &signed_out, sizeof(signed_out));
    note_write(out, sizeof(signed_out));
    return 0;
}

static int32_t np_check_callback(void)
{
    pthread_mutex_lock(&np_policy_lock);
    BbSwitchGuestCallback callback = active->np_state_callback;
    int pending = active->np_login_notification;
    active->np_login_notification = 0;
    pthread_mutex_unlock(&np_policy_lock);
    if (pending && callback.function) {
        const uint64_t args[] = {LOCAL_USER_ID, 1, 0, callback.userdata}; // Signed out, no NP ID.
        active->guest_call(callback.function, 4, args, active->opaque);
    }
    return 0;
}

static int32_t netctl_check_callback(void)
{
    // The offline interface starts disconnected. There are no interface
    // transitions to deliver to the registered NetCtl listeners.
    return 0;
}
