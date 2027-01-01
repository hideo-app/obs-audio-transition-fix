// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Transition Fix - OBS Studio plugin
// Copyright (C) 2026 Gabriele C.
//
// Three defects of libobs 33.1 (obs-studio#4695):
//
// 1. scene_audio_render(): the audio action of an item that is hidden or shown
//    takes effect in the middle of an audio block, but the show/hide
//    transition is in the audio tree from the next block only. Until the end
//    of the block a hidden item is mute and a shown one is at full volume.
//    Here such an action is held back until the end of the block: the item
//    stays as it was for the whole block, and the transition goes on from
//    there.
//
// 2. scene_enum_sources(): during a transition the source of the item can be
//    listed twice, inside the transition and by itself (always while it is
//    shown). OBS takes it for a source that is on air in two places and mixes
//    it at full volume, out of the transition: there is no fade in at all.
//    Here the audio tree gets it once, inside the transition.
//
// 3. obs_transition_audio_render(): when the sound gets to the end of the
//    transition before the picture, OBS plays the source it started from
//    until the picture ends too: a hidden item is back at full volume, a shown
//    one is mute (the second defect concealed it). Here it is the source the
//    transition goes to.
//
// This file uses the private structures of libobs: it is only valid for the
// versions in verified_versions, with the headers of that same version.

#include <obs-module.h>
#include <obs-internal.h>
#include <obs-scene.h>
#include <util/util_uint64.h>

#include <windows.h>

#include "audio-hook.h"

#define LOG(level, format, ...) blog(level, "[audio-transition-fix] " format, ##__VA_ARGS__)

/* Before adding a version: read again scene_audio_render(), scene_enum_sources(),
 * obs_transition_audio_render(), obs_transition_video_render2(),
 * set_visibility(), obs_sceneitem_set_visible(), push_audio_tree2() and the
 * structures, then run the tests. */
static const char *const verified_versions[] = {"33.1.0"};
/* The layout of the structures comes from the headers: one version per build. */
#if LIBOBS_API_VER != MAKE_SEMANTIC_VERSION(33, 1, 0)
#error "The libobs headers are not those of the verified version"
#endif

typedef bool (*audio_render_t)(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio_output,
			       uint32_t mixers, size_t channels, size_t sample_rate);

typedef void (*enum_sources_t)(void *data, obs_source_enum_proc_t enum_callback, void *param);

/* the parameter of enum_active_sources() in obs_source_enum_active_tree(),
 * private to obs-source.c */
struct source_enum_data {
	obs_source_enum_proc_t enum_callback;
	void *param;
};

/* No real action has this timestamp. As the first of the queue it is never
 * due, and scene_audio_render() does not go past the first that is not due. */
#define HELD_TIMESTAMP UINT64_MAX

/* seconds between two searches for private scenes */
#define SEARCH_INTERVAL 0.1f

/* set once, before any hook */
static audio_render_t original_render;
static enum_sources_t original_enum;
static obs_source_enum_proc_t active_tree_callback;

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool initialized;
static bool enabled; /* state_mutex */
static volatile long hidden_count;
static volatile long shown_count;

/* ------------------------------------------------------------------------- */
/* audio thread: no allocations and no log here                              */

static inline bool is_transitioning(const obs_source_t *transition)
{
	return transition && (transition->transitioning_audio || transition->transitioning_video);
}

/* the source an item takes its audio from, as in scene_audio_render() */
static inline obs_source_t *item_audio_source(const struct obs_scene_item *item)
{
	if (item->visible && is_transitioning(item->show_transition))
		return item->show_transition;
	if (!item->visible && is_transitioning(item->hide_transition))
		return item->hide_transition;
	return item->source;
}

/* start of the block of the scene, as in scene_audio_render(); 0 = no audio */
static uint64_t scene_block_start(const struct obs_scene *scene)
{
	uint64_t start = 0;

	for (struct obs_scene_item *item = scene->first_item; item; item = item->next) {
		if (!item->visible && !is_transitioning(item->hide_transition))
			continue;

		const obs_source_t *source = item_audio_source(item);
		if (obs_source_audio_pending(source))
			continue;

		const uint64_t ts = obs_source_get_audio_timestamp(source);
		if (ts && (!start || ts < start))
			start = ts;
	}

	return start;
}

static inline bool is_due(const struct item_action *action, uint64_t start, size_t sample_rate)
{
	return action->timestamp <= start ||
	       util_mul_div64(action->timestamp - start, sample_rate, 1000000000ULL) < AUDIO_OUTPUT_FRAMES;
}

/* Is there a transition to go on with, after this block? Not if it ended
 * before: an old action of a scene that was not on air, for example. */
static inline bool has_transition(const struct obs_scene_item *item, bool visible, uint64_t start)
{
	const obs_source_t *transition = visible ? item->show_transition : item->hide_transition;

	return is_transitioning(transition) &&
	       start < transition->transition_start_time + transition->transition_duration;
}

/* Hidden long before this block, when the scene was not on air: the fade is
 * already at some point, one more block at full volume would be heard. */
static inline bool is_late_hide(const struct item_action *action, uint64_t start, size_t sample_rate)
{
	return !action->visible &&
	       action->timestamp + util_mul_div64(AUDIO_OUTPUT_FRAMES, 1000000000ULL, sample_rate) < start;
}

static bool any_action(struct obs_scene *scene)
{
	for (struct obs_scene_item *item = scene->first_item; item; item = item->next) {
		pthread_mutex_lock(&item->actions_mutex);
		const bool found = item->audio_actions.num > 0;
		pthread_mutex_unlock(&item->actions_mutex);
		if (found)
			return true;
	}
	return false;
}

static bool hold_actions(struct obs_scene *scene, size_t sample_rate)
{
	bool held = false;

	if (!any_action(scene))
		return false;

	const uint64_t start = scene_block_start(scene);
	if (!start)
		return false; /* silence: OBS applies all the actions at once */

	for (struct obs_scene_item *item = scene->first_item; item; item = item->next) {
		pthread_mutex_lock(&item->actions_mutex);

		struct item_action *actions = item->audio_actions.array;
		const size_t num = item->audio_actions.num;

		if (num && is_due(&actions[0], start, sample_rate) &&
		    !(num > 1 && is_due(&actions[1], start, sample_rate)) &&
		    !is_late_hide(&actions[0], start, sample_rate) && has_transition(item, actions[0].visible, start)) {
			actions[0].timestamp = HELD_TIMESTAMP;
			held = true;
		}

		pthread_mutex_unlock(&item->actions_mutex);
	}

	return held;
}

/* what apply_scene_item_audio_actions() does, for the actions held back */
static void apply_held_actions(struct obs_scene *scene)
{
	for (struct obs_scene_item *item = scene->first_item; item; item = item->next) {
		bool applied = false;
		bool visible = false;

		pthread_mutex_lock(&item->actions_mutex);
		/* gone if set_visibility() emptied the queue in the meantime:
		 * it has set the state and the references by itself */
		if (item->audio_actions.num && item->audio_actions.array[0].timestamp == HELD_TIMESTAMP) {
			visible = item->audio_actions.array[0].visible;
			da_erase(item->audio_actions, 0);
			item->visible = visible;
			applied = true;
		}
		pthread_mutex_unlock(&item->actions_mutex);

		if (!applied)
			continue;

		os_atomic_inc_long(visible ? &shown_count : &hidden_count);

		if (!visible && os_atomic_dec_long(&item->active_refs) == 0)
			obs_source_remove_active_child(item->parent->source, item->source);
	}
}

/* The transitions have been rendered before their scene: this corrects their
 * output, the state of the transition is not touched. */
static void finish_transition(obs_source_t *transition, uint32_t mixers, size_t channels)
{
	/* against the graphics thread, that ends the transition */
	pthread_mutex_lock(&transition->transition_mutex);

	if (transition->transitioning_video && !transition->transitioning_audio) {
		const obs_source_t *to = transition->transition_sources[1];
		const bool audible = to && !to->audio_pending && !to->audio_is_duplicated && to->audio_ts &&
				     to->audio_ts == transition->audio_ts;

		for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
			if ((mixers & (1 << mix)) == 0)
				continue;

			for (size_t ch = 0; ch < channels; ch++) {
				float *out = transition->audio_output_buf[mix][ch];
				const float *in = audible ? to->audio_output_buf[mix][ch] : NULL;

				if (out && in)
					memcpy(out, in, AUDIO_OUTPUT_FRAMES * sizeof(float));
				else if (out)
					memset(out, 0, AUDIO_OUTPUT_FRAMES * sizeof(float));
			}
		}
	}

	pthread_mutex_unlock(&transition->transition_mutex);
}

static void finish_transitions(struct obs_scene *scene, uint32_t mixers, size_t channels)
{
	for (struct obs_scene_item *item = scene->first_item; item; item = item->next) {
		obs_source_t *source = item_audio_source(item);
		if (source != item->source)
			finish_transition(source, mixers, channels);
	}
}

static bool hooked_render(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio_output, uint32_t mixers,
			  size_t channels, size_t sample_rate)
{
	struct obs_scene *scene = data;

	/* Recursive, and taken before actions_mutex as in libobs. Kept during
	 * the original function too: the list of the items cannot change. */
	pthread_mutex_lock(&scene->audio_mutex);

	finish_transitions(scene, mixers, channels);
	const bool held = hold_actions(scene, sample_rate);
	const bool success = original_render(data, ts_out, audio_output, mixers, channels, sample_rate);
	if (held)
		apply_held_actions(scene);

	pthread_mutex_unlock(&scene->audio_mutex);

	return success;
}

/* Is this audio_callback() that builds the audio tree? The active tree is
 * also used to count the references: that must stay as it is. */
static bool is_audio_tree(obs_source_enum_proc_t enum_callback, void *param)
{
	if (enum_callback != active_tree_callback || !obs_in_task_thread(OBS_TASK_AUDIO))
		return false;

	const struct source_enum_data *tree = param;
	return tree->param && ((const struct obs_core_audio *)tree->param)->audio == obs_get_audio();
}

/* scene_enum_sources() for the active sources, without the second defect */
static void hooked_enum(void *data, obs_source_enum_proc_t enum_callback, void *param)
{
	struct obs_scene *scene = data;

	if (!is_audio_tree(enum_callback, param)) {
		original_enum(data, enum_callback, param);
		return;
	}

	pthread_mutex_lock(&scene->video_mutex);
	pthread_mutex_lock(&scene->audio_mutex);

	struct obs_scene_item *item = scene->first_item;
	while (item) {
		struct obs_scene_item *next = item->next;
		obs_source_t *source = item_audio_source(item);
		bool listed = false;

		obs_sceneitem_addref(item);

		if (source != item->source) {
			listed = source->transition_sources[0] == item->source ||
				 source->transition_sources[1] == item->source;
			enum_callback(scene->source, source, param);
		}
		if (!listed && os_atomic_load_long(&item->active_refs) > 0)
			enum_callback(scene->source, item->source, param);

		obs_sceneitem_release(item);
		item = next;
	}

	pthread_mutex_unlock(&scene->audio_mutex);
	pthread_mutex_unlock(&scene->video_mutex);
}

/* ------------------------------------------------------------------------- */
/* other threads                                                             */

static inline void replace(void *field, void *from, void *to)
{
	InterlockedCompareExchangePointer((void *volatile *)field, to, from);
}

/* "scene" and "group" have the same functions: no need to look at the id */
static inline void replace_functions(obs_source_t *source, bool hook)
{
	void *render = (void *)original_render, *hook_render = (void *)hooked_render;
	void *enum_active = (void *)original_enum, *hook_enum = (void *)hooked_enum;

	replace(&source->info.audio_render, hook ? render : hook_render, hook ? hook_render : render);
	replace(&source->info.enum_active_sources, hook ? enum_active : hook_enum, hook ? hook_enum : enum_active);
}

static bool hook_source(void *param, obs_source_t *source)
{
	UNUSED_PARAMETER(param);
	replace_functions(source, true);
	return true;
}

static bool unhook_source(void *param, obs_source_t *source)
{
	UNUSED_PARAMETER(param);
	replace_functions(source, false);
	return true;
}

static void source_created(void *param, calldata_t *cd)
{
	obs_source_t *source = calldata_ptr(cd, "source");

	UNUSED_PARAMETER(param);

	pthread_mutex_lock(&state_mutex);
	if (enabled && source)
		hook_source(NULL, source);
	pthread_mutex_unlock(&state_mutex);
}

/* There is no signal for the private scenes, such as the copy of the scene on
 * air in studio mode: look for them from time to time. */
static void search_scenes(void *param, float seconds)
{
	static float elapsed;

	UNUSED_PARAMETER(param);

	elapsed += seconds;
	if (elapsed < SEARCH_INTERVAL)
		return;
	elapsed = 0.0f;

	pthread_mutex_lock(&state_mutex);
	if (enabled)
		obs_enum_all_sources(hook_source, NULL);
	pthread_mutex_unlock(&state_mutex);
}

static bool version_verified(void)
{
	const char *version = obs_get_version_string();

	if (obs_get_version() == LIBOBS_API_VER) {
		for (size_t i = 0; i < OBS_COUNTOF(verified_versions); i++) {
			if (strcmp(version, verified_versions[i]) == 0)
				return true;
		}
	}

	LOG(LOG_WARNING, "OBS %s is not a verified version: the plugin does nothing", version);
	return false;
}

/* another plugin may have put its own function there */
static bool is_libobs_function(void *function)
{
	HMODULE owner = NULL;

	return function &&
	       GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				  (LPCWSTR)function, &owner) &&
	       owner == GetModuleHandleW(L"obs.dll");
}

static obs_source_enum_proc_t probe_callback;

static void probe_source(obs_source_t *parent, obs_source_t *child, void *param)
{
	UNUSED_PARAMETER(parent);
	UNUSED_PARAMETER(child);
	UNUSED_PARAMETER(param);
}

static void probe_enum(void *data, obs_source_enum_proc_t enum_callback, void *param)
{
	UNUSED_PARAMETER(data);
	const struct source_enum_data *tree = param;
	if (tree && tree->enum_callback == probe_source && tree->param == &probe_callback)
		probe_callback = enum_callback;
}

static bool probe_scene(obs_scene_t *scene, obs_source_t *source)
{
	if (!source || source->context.data != scene || scene->source != source || scene->first_item ||
	    scene->is_group || !source->info.id || strcmp(source->info.id, "scene") != 0 ||
	    source->info.type != OBS_SOURCE_TYPE_SCENE || !is_libobs_function((void *)source->info.audio_render) ||
	    !is_libobs_function((void *)source->info.enum_active_sources))
		return false;

	/* what does obs_source_enum_active_tree() give to a scene? */
	const enum_sources_t enum_active = source->info.enum_active_sources;
	source->info.enum_active_sources = probe_enum;
	obs_source_enum_active_tree(source, probe_source, &probe_callback);
	source->info.enum_active_sources = enum_active;

	if (!is_libobs_function((void *)probe_callback))
		return false;

	original_render = source->info.audio_render;
	original_enum = enum_active;
	active_tree_callback = probe_callback;
	return true;
}

/* a look at an empty scene: is everything where it should be? */
static bool find_originals(void)
{
	obs_scene_t *scene = obs_scene_create_private("audio-transition-fix probe");
	const bool ok = scene && probe_scene(scene, obs_scene_get_source(scene));

	obs_scene_release(scene);

	if (!ok)
		LOG(LOG_WARNING, "the scenes of this OBS are not as expected: the plugin does nothing");
	return ok;
}

bool atf_hook_init(void)
{
	if (!version_verified() || !find_originals())
		return false;

	signal_handler_t *signals = obs_get_signal_handler();
	signal_handler_connect(signals, "source_create", source_created, NULL);
	/* the scenes of the other canvases have this signal only */
	signal_handler_connect(signals, "source_create_canvas", source_created, NULL);
	obs_add_tick_callback(search_scenes, NULL);
	initialized = true;
	return true;
}

void atf_hook_enable(bool enable)
{
	if (!initialized)
		return;

	/* When it is turned off a call in progress goes on to its end: this
	 * code is still there. */
	pthread_mutex_lock(&state_mutex);
	enabled = enable;
	obs_enum_all_sources(enable ? hook_source : unhook_source, NULL);
	pthread_mutex_unlock(&state_mutex);
}

static void nothing(void *param)
{
	UNUSED_PARAMETER(param);
}

void atf_hook_free(void)
{
	if (!initialized)
		return;

	obs_remove_tick_callback(search_scenes, NULL);
	signal_handler_t *signals = obs_get_signal_handler();
	signal_handler_disconnect(signals, "source_create", source_created, NULL);
	signal_handler_disconnect(signals, "source_create_canvas", source_created, NULL);
	atf_hook_enable(false);
	initialized = false;

	/* OBS stops the audio thread before it unloads the plugins. If it ever
	 * did not, wait for a task at the end of an audio block: the blocks
	 * after it have the original function. */
	if (obs_get_audio())
		obs_queue_task(OBS_TASK_AUDIO, nothing, NULL, true);
}

void atf_hook_counters(long *hidden, long *shown)
{
	*hidden = os_atomic_load_long(&hidden_count);
	*shown = os_atomic_load_long(&shown_count);
}
