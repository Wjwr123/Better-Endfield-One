// Included inside BetterEndfieldNext::CameraModule's anonymous namespace, after
// first-person and free-camera runtimes. Implements an over-the-shoulder
// third-person camera ("Silver Palace Third-Person") with:
//   - Character-height-adaptive stabilized shoulder anchor (no head-bobbing)
//   - Configurable distance, lateral shoulder offset, height offset, and FOV
//   - Smooth left/right shoulder mirroring
//   - Optional mouse-wheel distance adjustment
//   - Optional upward-pitch smooth pull-in (flattened ellipsoid arc)
//   - Optional UnityEngine.Physics.Raycast wall/floor collision pull-in
//   - Automatic anti-dither and cinematic/UI/menu yielding

struct SilverThirdPersonSession {
    void* character = nullptr;
    uint32_t character_handle = 0;
    void* model = nullptr;
    uint32_t model_handle = 0;
    void* body = nullptr;
    uint32_t body_handle = 0;
    int32_t character_layer = -1;
    float reference_height = 1.45f;
    bool height_calibrated = false;

    Vector3 smoothed_anchor{};
    bool smoothed_anchor_valid = false;
    float current_side_sign = 1.0f;
    float current_ray_length = -1.0f;
    double last_step_time = -1.0;
    uint64_t patch_count = 0;
};
SilverThirdPersonSession g_silver;

#if defined(_WIN32)
bool InvokePhysicsRaycastRaw(
    const BE_HostApiV1* host,
    const void* method_info,
    void** arguments,
    void** boxed_result) {
    *boxed_result = nullptr;
    void* exception = nullptr;
    __try {
        *boxed_result = host->runtime_invoke(
            host->context, method_info, nullptr, arguments, &exception);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *boxed_result = nullptr;
        return false;
    }
    return exception == nullptr && *boxed_result != nullptr;
}
#else
bool InvokePhysicsRaycastRaw(
    const BE_HostApiV1* host,
    const void* method_info,
    void** arguments,
    void** boxed_result) {
    *boxed_result = nullptr;
    void* exception = nullptr;
    *boxed_result = host->runtime_invoke(
        host->context, method_info, nullptr, arguments, &exception);
    return exception == nullptr && *boxed_result != nullptr;
}
#endif

bool QuerySilverWallDistance(
    Vector3 origin,
    Vector3 direction,
    float max_distance,
    int32_t ignore_layer,
    float& hit_distance) {
    if (!g_silver_raycast_ready || g_raycast_hit_distance_offset < 0 ||
        !g_host || !g_host->runtime_invoke || !IsFinite(origin) ||
        !IsFinite(direction) || !std::isfinite(max_distance) || max_distance <= 0.05f) {
        return false;
    }
    const MethodContract* raycast = Contract("unity.physics.raycast");
    if (!raycast || !raycast->resolved || !raycast->method_info) {
        return false;
    }

    alignas(16) uint8_t hit_buffer[0x80]{};
    float distance_arg = max_distance;
    // Always exclude IgnoreRaycast (layer 2). Exclude the character's own layer
    // only when it is a dedicated non-Default layer (> 0).
    int32_t layer_mask = ~(1 << 2);
    if (ignore_layer > 0 && ignore_layer < 31) {
        layer_mask &= ~(1 << ignore_layer);
    }
    int32_t query_trigger = 1; // QueryTriggerInteraction.Ignore
    void* arguments[6]{
        &origin,
        &direction,
        hit_buffer,
        &distance_arg,
        &layer_mask,
        &query_trigger
    };

    void* boxed = nullptr;
    if (!InvokePhysicsRaycastRaw(g_host, raycast->method_info, arguments, &boxed)) {
        return false;
    }
    bool hit = false;
    if (!Unbox(boxed, hit) || !hit) {
        return false;
    }

    float parsed = 0.0f;
    if (static_cast<size_t>(g_raycast_hit_distance_offset) + sizeof(parsed) > sizeof(hit_buffer)) {
        return false;
    }
    std::memcpy(&parsed, hit_buffer + g_raycast_hit_distance_offset, sizeof(parsed));
    if (!std::isfinite(parsed) || parsed < 0.0f || parsed > max_distance + 0.05f) {
        return false;
    }
    hit_distance = parsed;
    return true;
}

void ReleaseSilverTarget() {
    if (g_silver.body_handle && g_host && g_host->gchandle_free) {
        g_host->gchandle_free(g_host->context, g_silver.body_handle);
    }
    if (g_silver.model_handle && g_host && g_host->gchandle_free) {
        g_host->gchandle_free(g_host->context, g_silver.model_handle);
    }
    if (g_silver.character_handle && g_host && g_host->gchandle_free) {
        g_host->gchandle_free(g_host->context, g_silver.character_handle);
    }
    g_silver.body_handle = 0;
    g_silver.model_handle = 0;
    g_silver.character_handle = 0;
    g_silver.body = nullptr;
    g_silver.model = nullptr;
    g_silver.character = nullptr;
    g_silver.character_layer = -1;
    g_silver.reference_height = 1.45f;
    g_silver.height_calibrated = false;
}

void ResetSilverSmoothing() {
    g_silver.smoothed_anchor_valid = false;
    g_silver.current_ray_length = -1.0f;
    g_silver.last_step_time = -1.0;
}

void CalibrateSilverHeight() {
    if (g_silver.height_calibrated || !g_silver.body || !IsObjectAlive(g_silver.body)) {
        return;
    }
    void* head = ResolvePlayerHeadTransform(g_silver.body);
    if (!head || !IsObjectAlive(head)) {
        return;
    }
    Vector3 body_pos{};
    Vector3 head_pos{};
    if (!GetValue(Contract("unity.transform.position.get"), g_silver.body, body_pos) ||
        !GetValue(Contract("unity.transform.position.get"), head, head_pos) ||
        !IsFinite(body_pos) || !IsFinite(head_pos)) {
        return;
    }
    const float delta_y = head_pos.y - body_pos.y;
    if (std::isfinite(delta_y) && delta_y >= 0.75f && delta_y <= 2.20f) {
        g_silver.reference_height = std::clamp(delta_y, 0.90f, 1.95f);
        g_silver.height_calibrated = true;
    }
}

bool RefreshSilverTarget() {
    void* character = Invoke(Contract("player_controller.get_main_character"), nullptr, nullptr);
    void* model = FindModelObjectForCharacter(character);
    if (model && !IsObjectAlive(model)) {
        model = nullptr;
    }
    const bool body_lost = g_silver.body && !IsObjectAlive(g_silver.body);
    if (character != g_silver.character || model != g_silver.model || body_lost) {
        ReleaseSilverTarget();
        ResetSilverSmoothing();
    }
    if (!character || !model) {
        return false;
    }
    if (!g_silver.model) {
        void* body = Invoke(Contract("unity.game_object.transform"), model, nullptr);
        if (!body || !IsObjectAlive(body)) {
            return false;
        }
        g_silver.character = character;
        g_silver.model = model;
        g_silver.body = body;
        if (g_host && g_host->gchandle_new) {
            g_silver.character_handle = g_host->gchandle_new(g_host->context, character, 0);
            g_silver.model_handle = g_host->gchandle_new(g_host->context, model, 0);
            g_silver.body_handle = g_host->gchandle_new(g_host->context, body, 0);
        }
        int layer = -1;
        if (GetValue(Contract("unity.game_object.layer.get"), model, layer)) {
            g_silver.character_layer = layer;
        }
    }
    CalibrateSilverHeight();
    return g_silver.body && IsObjectAlive(g_silver.body);
}

bool SilverShouldYield(void* brain) {
    if (!brain || !IsObjectAlive(brain)) {
        return true;
    }
    void* camera = Invoke(Contract("unity.camera.main"), nullptr, nullptr);
    if (!camera || !IsObjectAlive(camera)) {
        return true;
    }
    bool orthographic = false;
    if (GetValue(Contract("unity.camera.orthographic.get"), camera, orthographic) && orthographic) {
        return true;
    }
    const MethodContract* game_object = Contract("unity.component.game_object");
    if (!game_object || !game_object->resolved) {
        return true;
    }
    void* brain_object = Invoke(game_object, brain, nullptr);
    void* camera_object = Invoke(game_object, camera, nullptr);
    if (!brain_object || brain_object != camera_object) {
        return true;
    }
    if (!RefreshSilverTarget()) {
        return true;
    }
    if (g_silver_auto_yield_cinematic.load(std::memory_order_relaxed)) {
        bool in_cinematic = false;
        if (GetValue(Contract("fp.entity.in_cinematic"), g_silver.character, in_cinematic) &&
            in_cinematic) {
            return true;
        }
        bool alive = true;
        if (GetValue(Contract("fp.entity.alive"), g_silver.character, alive) && !alive) {
            return true;
        }
    }
    return false;
}

bool EnterSilverThirdPerson(const char* reason) {
    if (!g_state_layout.ready || !g_push_state_hook_ready) {
        Log("Silver third-person camera is unavailable: Cinemachine CameraState hook is not ready.");
        return false;
    }
    if (g_free_camera_active) {
        ExitFreeCamera("switching to silver third-person");
    }
    if (g_first_person_active.load(std::memory_order_acquire)) {
        ExitFirstPerson("switching to silver third-person");
    }
    g_silver_wheel.store(0, std::memory_order_relaxed);
    g_silver.current_side_sign = g_silver_side_sign.load(std::memory_order_relaxed);
    ResetSilverSmoothing();
    g_silver.patch_count = 0;
    g_silver_yielding.store(false, std::memory_order_release);
    g_silver_active.store(true, std::memory_order_release);
    g_silver_user_dismissed = false;

    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
        "Silver third-person enabled (%s): dist=%.2f, right=%.2f, up=%.2f, fov=%.1f, "
        "smooth=%.2f, pitchPull=%s, wallAvoid=%s, raycast=%s",
        reason ? reason : "manual",
        g_silver_distance.load(std::memory_order_relaxed),
        g_silver_shoulder_offset.load(std::memory_order_relaxed),
        g_silver_height_offset.load(std::memory_order_relaxed),
        g_silver_fov.load(std::memory_order_relaxed),
        g_silver_smoothing.load(std::memory_order_relaxed),
        g_silver_pitch_pull_in.load(std::memory_order_relaxed) ? "true" : "false",
        g_silver_wall_avoidance.load(std::memory_order_relaxed) ? "true" : "false",
        g_silver_raycast_ready ? "ready" : "unavailable");
    Log(buffer);
    return true;
}

void ExitSilverThirdPerson(const char* reason, bool mark_dismissed) {
    if (mark_dismissed) {
        g_silver_user_dismissed = true;
    }
    const bool was_active = g_silver_active.exchange(false, std::memory_order_acq_rel);
    g_silver_yielding.store(false, std::memory_order_release);
    g_silver_wheel_capture.store(false, std::memory_order_relaxed);
    g_silver_wheel.store(0, std::memory_order_relaxed);
    ReleaseSilverTarget();
    ResetSilverSmoothing();
    if (was_active) {
        Log(std::string("Silver third-person disabled: ") + (reason ? reason : "unknown") +
            " (patched frames=" + std::to_string(g_silver.patch_count) + ").");
    }
}

void ApplySilverThirdPersonState(void* state) {
    if (!state || !g_state_layout.ready || !g_silver.body || !IsObjectAlive(g_silver.body)) {
        return;
    }

    Quaternion raw{}, correction{};
    float dutch = 0.0f;
    if (!ReadBytes(state, g_state_layout.raw_orientation, &raw, sizeof(raw)) ||
        !ReadBytes(state, g_state_layout.orientation_correction, &correction, sizeof(correction)) ||
        !ReadBytes(state, g_state_layout.lens + g_state_layout.lens_dutch, &dutch, sizeof(dutch)) ||
        !IsUnitQuaternion(raw) || !IsUnitQuaternion(correction) || !std::isfinite(dutch)) {
        return;
    }

    Vector3 body_pos{};
    if (!GetValue(Contract("unity.transform.position.get"), g_silver.body, body_pos) ||
        !IsFinite(body_pos)) {
        return;
    }

    const double now = NowSeconds();
    float dt = 1.0f / 60.0f;
    if (g_silver.last_step_time > 0.0) {
        dt = static_cast<float>(std::clamp(now - g_silver.last_step_time, 0.001, 0.1));
    }
    g_silver.last_step_time = now;

    // Consume mouse-wheel zoom adjustments when enabled.
    const int wheel_ticks = g_silver_wheel.exchange(0, std::memory_order_relaxed);
    if (wheel_ticks != 0 && g_silver_wheel_zoom.load(std::memory_order_relaxed)) {
        const float base = g_silver_distance.load(std::memory_order_relaxed);
        const float current_offset = g_silver_wheel_offset.load(std::memory_order_relaxed);
        const float delta = -static_cast<float>(wheel_ticks) / 120.0f * 0.14f;
        const float next_dist = std::clamp(base + current_offset + delta, 0.6f, 4.5f);
        g_silver_wheel_offset.store(next_dist - base, std::memory_order_relaxed);
    }

    // Character-height-adaptive root anchor (no head-bobbing).
    const Vector3 raw_anchor{
        body_pos.x,
        body_pos.y + g_silver.reference_height,
        body_pos.z
    };
    const float smoothing = std::clamp(g_silver_smoothing.load(std::memory_order_relaxed), 0.0f, 0.90f);
    if (!g_silver.smoothed_anchor_valid ||
        Magnitude(Subtract(raw_anchor, g_silver.smoothed_anchor)) > 6.0f ||
        smoothing <= 0.001f) {
        g_silver.smoothed_anchor = raw_anchor;
        g_silver.smoothed_anchor_valid = true;
    } else {
        const float tau = smoothing * 0.14f;
        const float alpha = 1.0f - std::exp(-dt / std::max(tau, 0.001f));
        g_silver.smoothed_anchor = Add(
            g_silver.smoothed_anchor,
            Scale(Subtract(raw_anchor, g_silver.smoothed_anchor), alpha));
    }

    // Smooth left/right shoulder side transition.
    const float target_sign = g_silver_side_sign.load(std::memory_order_relaxed) < 0.0f ? -1.0f : 1.0f;
    const float side_alpha = 1.0f - std::exp(-dt / 0.06f);
    g_silver.current_side_sign += (target_sign - g_silver.current_side_sign) * side_alpha;

    const float roll = dutch * 0.00872664626f;
    const Quaternion orientation = NormalizeRotation(Multiply(Multiply(raw, correction),
        Quaternion{0.0f, 0.0f, std::sin(roll), std::cos(roll)}));
    const Vector3 forward = RotateVector(orientation, Vector3{0.0f, 0.0f, 1.0f});
    const Vector3 right = RotateVector(orientation, Vector3{1.0f, 0.0f, 0.0f});
    const Vector3 up = RotateVector(orientation, Vector3{0.0f, 1.0f, 0.0f});
    if (!IsFinite(forward) || !IsFinite(right) || !IsFinite(up)) {
        return;
    }

    const float base_distance = std::clamp(
        g_silver_distance.load(std::memory_order_relaxed) +
            g_silver_wheel_offset.load(std::memory_order_relaxed),
        0.6f, 4.5f);
    float effective_distance = base_distance;
    float pitch_lift = 0.0f;

    // Optional upward-pitch smooth pull-in (flattened ellipsoid arc when looking up).
    if (g_silver_pitch_pull_in.load(std::memory_order_relaxed)) {
        const float pitch_deg = std::asin(std::clamp(forward.y, -1.0f, 1.0f)) * 57.2957795f;
        if (pitch_deg > 12.0f) {
            const float t = std::clamp((pitch_deg - 12.0f) / 53.0f, 0.0f, 1.0f);
            const float s = t * t * (3.0f - 2.0f * t);
            effective_distance = std::max(0.62f, base_distance * (1.0f - 0.32f * s));
            pitch_lift = 0.06f * s;
        }
    }

    const float height_offset = g_silver_height_offset.load(std::memory_order_relaxed) + pitch_lift;
    const float shoulder_offset = g_silver_shoulder_offset.load(std::memory_order_relaxed) *
        g_silver.current_side_sign;

    const Vector3 shoulder_origin = Add(g_silver.smoothed_anchor, Vector3{0.0f, height_offset, 0.0f});
    const Vector3 desired_camera = Add(
        Add(shoulder_origin, Scale(right, shoulder_offset)),
        Scale(forward, -effective_distance));

    Vector3 final_camera = desired_camera;
    const Vector3 ray = Subtract(desired_camera, shoulder_origin);
    const float ray_len = Magnitude(ray);
    if (ray_len > 0.25f) {
        const Vector3 ray_dir = Scale(ray, 1.0f / ray_len);
        float target_len = ray_len;
        if (g_silver_wall_avoidance.load(std::memory_order_relaxed) && g_silver_raycast_ready) {
            float hit_dist = 0.0f;
            if (QuerySilverWallDistance(
                    shoulder_origin, ray_dir, ray_len + 0.15f, g_silver.character_layer, hit_dist) &&
                hit_dist >= 0.22f && hit_dist < ray_len + 0.12f) {
                target_len = std::clamp(hit_dist - 0.15f, 0.32f, ray_len);
            }
        }
        if (g_silver.current_ray_length < 0.0f || g_silver.current_ray_length > ray_len + 2.0f) {
            g_silver.current_ray_length = target_len;
        } else {
            const float wall_tau = target_len < g_silver.current_ray_length ? 0.015f : 0.16f;
            const float wall_alpha = 1.0f - std::exp(-dt / wall_tau);
            g_silver.current_ray_length += (target_len - g_silver.current_ray_length) * wall_alpha;
        }
        final_camera = Add(shoulder_origin, Scale(ray_dir, g_silver.current_ray_length));
    }

    if (!IsFinite(final_camera)) {
        return;
    }

    const float fov = std::clamp(g_silver_fov.load(std::memory_order_relaxed), 30.0f, 110.0f);
    const Vector3 no_correction{};
    const int32_t lens = g_state_layout.lens;

    WriteBytes(state, g_state_layout.raw_position, &final_camera, sizeof(final_camera));
    WriteBytes(state, g_state_layout.position_correction, &no_correction, sizeof(no_correction));
    WriteBytes(state, lens + g_state_layout.lens_field_of_view, &fov, sizeof(fov));
    ++g_silver.patch_count;
}

thread_local bool t_in_silver_pump = false;
void PumpSilverThirdPerson(bool allow_thread_capture = true) {
    if (t_in_silver_pump || !OnCameraUnityThread(allow_thread_capture)) {
        return;
    }
    struct Guard {
        Guard() { t_in_silver_pump = true; }
        ~Guard() { t_in_silver_pump = false; }
    } guard;

    const bool allowed = g_silver_enabled.load(std::memory_order_acquire) &&
        g_silver_contract_ready;
    const bool exit_requested = g_silver_exit_request.exchange(false, std::memory_order_acq_rel);
    if (!allowed || exit_requested) {
        g_silver_toggle_request.store(false, std::memory_order_release);
        g_silver_shoulder_swap_request.store(false, std::memory_order_release);
        ExitSilverThirdPerson(exit_requested ? "requested exit" : "feature disabled");
        return;
    }

    if (g_silver_shoulder_swap_request.exchange(false, std::memory_order_acq_rel)) {
        const float next = g_silver_side_sign.load(std::memory_order_relaxed) < 0.0f ? 1.0f : -1.0f;
        g_silver_side_sign.store(next, std::memory_order_relaxed);
        Log(next > 0.0f ? "Silver third-person: switched to right shoulder (character on left)."
                        : "Silver third-person: switched to left shoulder (character on right).");
    }

    if (g_silver_toggle_request.exchange(false, std::memory_order_acq_rel)) {
        if (g_silver_active.load(std::memory_order_acquire)) {
            g_silver_user_dismissed = true;
            ExitSilverThirdPerson("toggle hotkey");
        } else {
            EnterSilverThirdPerson("toggle hotkey");
        }
        return;
    }

    if (!g_silver_active.load(std::memory_order_acquire) &&
        g_silver_default_active.load(std::memory_order_acquire) &&
        !g_silver_user_dismissed &&
        !g_free_camera_active &&
        !g_first_person_active.load(std::memory_order_acquire) &&
        !MmdDirectorCameraActive()) {
        if (RefreshSilverTarget()) {
            bool in_cinematic = false;
            if (!g_silver_auto_yield_cinematic.load(std::memory_order_relaxed) ||
                !GetValue(Contract("fp.entity.in_cinematic"), g_silver.character, in_cinematic) ||
                !in_cinematic) {
                EnterSilverThirdPerson("default active");
            }
        }
    }
}
