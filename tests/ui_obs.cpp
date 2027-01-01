// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Transition Fix - OBS Studio plugin
// Copyright (C) 2026 Gabriele C.
//
// Test plugin: hides and shows items in the real OBS window and records the
// mix; tests/check_flac.py looks at the recordings. To be put with
// audio-transition-fix (and media-clip, if there is) in a PORTABLE COPY of
// OBS: it closes OBS when it is done.
// Run it twice: the recording settings (FLAC) are used from the second start.
// Environment:
//   ATF_UI_OUT   folder for ui.log and the recordings
//   ATF_UI_TONE  video of at least 10 minutes with a steady 440 Hz tone
//   ATF_UI_PAIRS hides and shows of the long recordings (default 200)

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs.hpp>
#include <util/config-file.h>
#include <util/platform.h>

#include <QAction>
#include <QApplication>
#include <QEventLoop>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QTimer>

#include <cstdarg>
#include <cstdio>
#include <random>
#include <string>

OBS_DECLARE_MODULE()

static std::string g_out;
static int fails = 0;
static std::mt19937 rng(99);

static void Log(const char *format, ...)
{
	FILE *f = fopen((g_out + "/ui.log").c_str(), "a");
	if (!f)
		return;
	va_list a;
	va_start(a, format);
	vfprintf(f, format, a);
	va_end(a);
	fclose(f);
}
#define CHECK(cond)                                                       \
	do {                                                              \
		if (!(cond)) {                                            \
			Log("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			fails++;                                          \
		}                                                         \
	} while (0)

static void Wait(int ms)
{
	QEventLoop loop;
	QTimer::singleShot(ms, Qt::PreciseTimer, &loop, &QEventLoop::quit);
	loop.exec();
}
static int Random(int from, int to)
{
	return std::uniform_int_distribution<int>(from, to)(rng);
}

static QAction *MenuItem()
{
	auto *window = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	for (QAction *a : window->findChildren<QAction *>())
		if (a->isCheckable() && (a->text().startsWith("Fix the audio") || a->text().startsWith("Correggi l'audio")))
			return a;
	return nullptr;
}
static void TurnPlugin(bool on)
{
	QAction *a = MenuItem();
	CHECK(a);
	if (a && a->isChecked() != on)
		a->trigger();
	CHECK(a && a->isChecked() == on);
}

static void SetTransitions(obs_sceneitem_t *item, uint32_t ms)
{
	for (bool show : {true, false}) {
		OBSSourceAutoRelease t = obs_source_create_private("fade_transition", "t", nullptr);
		obs_sceneitem_set_transition(item, show, t);
		obs_sceneitem_set_transition_duration(item, show, ms);
	}
}

static void StartRecording()
{
	obs_frontend_recording_start();
	for (int i = 0; i < 50 && !obs_frontend_recording_active(); i++)
		Wait(100);
	CHECK(obs_frontend_recording_active());
	Wait(700);
}
static void StopRecording(const char *name)
{
	Wait(400);
	obs_frontend_recording_stop();
	for (int i = 0; i < 50 && obs_frontend_recording_active(); i++)
		Wait(100);
	Wait(500);
	char *file = obs_frontend_get_last_recording();
	CHECK(file && *file);
	if (file && os_rename(file, (g_out + "/" + name + ".mkv").c_str()) != 0) {
		Log("FAIL cannot rename %s\n", file);
		fails++;
	}
	bfree(file);
}
static void Toggle(obs_sceneitem_t *item, int pairs, uint32_t ms)
{
	SetTransitions(item, ms);
	for (int i = 0; i < pairs * 2; i++) {
		obs_sceneitem_set_visible(item, i % 2);
		Wait((int)ms + Random(90, 150));
	}
}
static void Record(const char *name, obs_sceneitem_t *item, int pairs, uint32_t ms = 150)
{
	StartRecording();
	Toggle(item, pairs, ms);
	StopRecording(name);
	Log("recorded %s: %d pairs\n", name, pairs);
}

static OBSSourceAutoRelease Tone(const char *id, const char *name)
{
	OBSDataAutoRelease d = obs_data_create();
	const char *file = getenv("ATF_UI_TONE");
	obs_data_set_string(d, "local_file", file);
	obs_data_set_string(d, "file", file);
	obs_data_set_bool(d, "restart_on_activate", false);
	return obs_source_create(id, name, d, nullptr);
}
static obs_scene_t *OnAir()
{
	OBSSourceAutoRelease t = obs_get_output_source(0);
	OBSSourceAutoRelease s = obs_transition_get_active_source(t);
	return obs_scene_from_source(s); /* kept by the transition */
}

static void Test()
{
	auto *window = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	/* the profile and the scenes of the run before are still there */
	const std::string run = std::to_string(os_gettime_ns());
	const std::string mainName = "ATF main " + run, toneName = "tone " + run;
	const int pairs = getenv("ATF_UI_PAIRS") ? atoi(getenv("ATF_UI_PAIRS")) : 200;

	config_t *profile = obs_frontend_get_profile_config();
	config_set_string(profile, "Output", "Mode", "Advanced");
	config_set_string(profile, "AdvOut", "RecType", "Standard");
	config_set_string(profile, "AdvOut", "RecFilePath", g_out.c_str());
	config_set_string(profile, "AdvOut", "RecFormat2", "mkv");
	config_set_string(profile, "AdvOut", "RecEncoder", "obs_x264");
	config_set_string(profile, "AdvOut", "RecAudioEncoder", "ffmpeg_flac");
	config_set_uint(profile, "AdvOut", "RecTracks", 1);
	config_save(profile);

	/* only what the test plays has to be in the mix */
	for (int i = 1; i < MAX_CHANNELS; i++)
		obs_set_output_source(i, nullptr);

	{
		OBSSceneAutoRelease scene = obs_scene_create(mainName.c_str());
		OBSSceneAutoRelease other = obs_scene_create(("ATF other " + run).c_str());
		obs_frontend_set_current_scene(obs_scene_get_source(scene));
		Wait(1000);

		/* 1. the long recordings, one with the plugin off */
		OBSSourceAutoRelease tone = Tone("ffmpeg_source", toneName.c_str());
		obs_sceneitem_t *item = obs_scene_add(scene, tone);
		Wait(1000);
		TurnPlugin(false);
		Record("tone-off", item, pairs);
		TurnPlugin(true);
		Record("tone-on", item, pairs);
		/* the default duration of OBS */
		Record("tone-on-300", item, 20, 300);

		/* 2. studio mode: on air there is a private copy */
		obs_frontend_set_preview_program_mode(true);
		Wait(1000);
		obs_sceneitem_t *copy = obs_scene_find_source(OnAir(), toneName.c_str());
		CHECK(copy);
		CHECK(OnAir() != scene);
		if (copy)
			Record("studio-on", copy, 20);
		for (int i = 0; i < 6; i++) {
			/* hidden in the preview, then on air */
			obs_sceneitem_set_visible(item, i % 2);
			Wait(Random(0, 300));
			obs_frontend_preview_program_trigger_transition();
			Wait(Random(300, 900));
		}
		Wait(1000);
		obs_frontend_set_preview_program_mode(false);
		Wait(1000);
		obs_sceneitem_set_visible(item, true);
		Wait(500);

		/* 3. media-clip, if it is there */
		obs_sceneitem_remove(item);
		OBSSourceAutoRelease clip = Tone("media_clip_source", "clip");
		if (obs_source_get_type(clip) == OBS_SOURCE_TYPE_INPUT && obs_source_get_output_flags(clip)) {
			item = obs_scene_add(scene, clip);
			Wait(1500);
			Record("clip-on", item, 20);
			obs_sceneitem_remove(item);
		} else {
			Log("media-clip not tested\n");
		}

		/* 4. the real microphone and desktop audio: not in the recorded
		 * track, only the behaviour is checked */
		for (const char *id : {"wasapi_input_capture", "wasapi_output_capture"}) {
			OBSSourceAutoRelease device = obs_source_create(id, id, nullptr, nullptr);
			CHECK(device);
			obs_source_set_audio_mixers(device, 0);
			item = obs_scene_add(scene, device);
			Wait(500);
			CHECK(obs_source_active(device));
			Toggle(item, 15, 60);
			obs_sceneitem_set_visible(item, false);
			Wait(500);
			CHECK(!obs_source_active(device));
			obs_sceneitem_set_visible(item, true);
			Wait(500);
			CHECK(obs_source_active(device));
			obs_sceneitem_remove(item);
			Wait(200);
			CHECK(!obs_source_active(device));
			Log("%s: done\n", id);
		}

		/* 5. scene changes in the middle of the transitions */
		item = obs_scene_add(scene, tone);
		SetTransitions(item, 200);
		for (int i = 0; i < 20; i++) {
			obs_sceneitem_set_visible(item, i % 2);
			Wait(Random(0, 200));
			obs_frontend_set_current_scene(obs_scene_get_source(i % 2 ? scene : other));
			Wait(Random(0, 400));
		}
		obs_frontend_set_current_scene(obs_scene_get_source(scene));
		Wait(800);
		obs_sceneitem_set_visible(item, true);
		Wait(500);
		CHECK(obs_source_active(tone));
		Log("scene changes: done\n");

		/* 6. another collection, in the middle of a transition */
		obs_sceneitem_set_visible(item, false);
		Wait(60);
	}
	char *first = obs_frontend_get_current_scene_collection();
	CHECK(obs_frontend_add_scene_collection(("ATF second " + run).c_str()));
	Wait(1500);
	obs_frontend_set_current_scene_collection(first);
	bfree(first);
	Wait(1500);
	Log("collections: done\n");

	/* 7. OBS closed in the middle of a transition */
	OBSSourceAutoRelease main = obs_get_source_by_name(mainName.c_str());
	CHECK(main);
	obs_sceneitem_t *item = obs_scene_find_source(obs_scene_from_source(main), toneName.c_str());
	CHECK(item);
	if (item) {
		obs_sceneitem_set_visible(item, !obs_sceneitem_visible(item));
		Wait(50);
	}
	Log(fails ? "%d FAILED\n" : "all passed\n", fails);
	QTimer::singleShot(0, window, &QWidget::close);
}

bool obs_module_load(void)
{
	const char *out = getenv("ATF_UI_OUT");
	if (!out || !getenv("ATF_UI_TONE"))
		return false;
	g_out = out;
	obs_frontend_add_event_callback(
		[](enum obs_frontend_event e, void *) {
			if (e == OBS_FRONTEND_EVENT_FINISHED_LOADING)
				QTimer::singleShot(1500, qApp, Test);
		},
		nullptr);
	return true;
}
