// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Transition Fix - OBS Studio plugin
// Copyright (C) 2026 Gabriele C.
//
// Loads the plugin in libobs and looks at every sample of the program mix
// while items are hidden and shown. The sound is a constant level: a sample of
// the mix is the gain of the item at that moment.
//
//   audio_obs <audio-transition-fix.dll> <data dir> <obs-studio dir> <test> [n]
// run from the bin/64bit folder of OBS

#include <obs.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>
#include <dbghelp.h>

static int fails = 0;
#define CHECK(cond)                                                            \
	do {                                                                   \
		if (!(cond)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			fails++;                                               \
		}                                                              \
	} while (0)

/* low: OBS clips the mix at 1, and the soak has ten sources */
static const float LEVEL = 0.0625f;
static const int RATE = 48000;
static std::mt19937 rng(1234);

static void (*SetEnabled)(bool) = nullptr;
static void (*GetCounters)(long *, long *) = nullptr;

/* where are we? (the symbols of OBS are next to its DLLs) */
static void PrintStack(CONTEXT *context)
{
	static std::mutex lock;
	std::lock_guard<std::mutex> l(lock);
	HANDLE process = GetCurrentProcess();
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
	SymInitialize(process, nullptr, TRUE);
	CONTEXT c = *context;
	STACKFRAME64 f = {};
	f.AddrPC.Offset = c.Rip;
	f.AddrFrame.Offset = c.Rbp;
	f.AddrStack.Offset = c.Rsp;
	f.AddrPC.Mode = f.AddrFrame.Mode = f.AddrStack.Mode = AddrModeFlat;
	for (int i = 0; i < 25 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &f, &c, nullptr,
					      SymFunctionTableAccess64, SymGetModuleBase64, nullptr); i++) {
		char buf[sizeof(SYMBOL_INFO) + 256] = {};
		auto *symbol = (SYMBOL_INFO *)buf;
		symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen = 255;
		DWORD64 offset = 0;
		SymFromAddr(process, f.AddrPC.Offset, &offset, symbol);
		printf("    %s +0x%llx\n", symbol->Name, offset);
	}
	SymCleanup(process);
}

static LONG WINAPI OnCrash(EXCEPTION_POINTERS *e)
{
	printf("CRASH %08lx\n", e->ExceptionRecord->ExceptionCode);
	PrintStack(e->ContextRecord);
	TerminateProcess(GetCurrentProcess(), 99);
	return EXCEPTION_EXECUTE_HANDLER;
}

static int Random(int from, int to)
{
	return std::uniform_int_distribution<int>(from, to)(rng);
}

static void Sleep_(int ms)
{
	os_sleep_ms(ms);
}

/* ---- a source with a constant level --------------------------------------- */

struct Level {
	obs_source_t *source;
	float level;
	std::atomic<bool> stop{false};
	std::thread thread;
};

static void LevelThread(Level *s)
{
	float samples[480];
	std::fill(std::begin(samples), std::end(samples), s->level);
	const uint64_t start = os_gettime_ns();
	for (uint64_t n = 0; !s->stop; n++) {
		os_sleepto_ns(start + n * 10000000ULL);
		obs_source_audio a = {};
		a.data[0] = a.data[1] = (const uint8_t *)samples;
		a.frames = 480;
		a.speakers = SPEAKERS_STEREO;
		a.format = AUDIO_FORMAT_FLOAT_PLANAR;
		a.samples_per_sec = RATE;
		a.timestamp = start + n * 10000000ULL;
		obs_source_output_audio(s->source, &a);
	}
}

/* with video: like a media source; without: like a microphone */
static void RegisterLevel(const char *id, bool video)
{
	obs_source_info i = {};
	i.id = id;
	i.type = OBS_SOURCE_TYPE_INPUT;
	i.output_flags = OBS_SOURCE_AUDIO;
	if (video)
		i.output_flags |= OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	i.get_name = [](void *) { return "level"; };
	i.create = [](obs_data_t *settings, obs_source_t *source) -> void * {
		auto *s = new Level;
		s->source = source;
		s->level = obs_data_get_bool(settings, "silent") ? 0.0f : LEVEL;
		s->thread = std::thread(LevelThread, s);
		return s;
	};
	i.destroy = [](void *d) {
		auto *s = (Level *)d;
		s->stop = true;
		s->thread.join();
		delete s;
	};
	if (video) {
		i.get_width = [](void *) -> uint32_t { return 64; };
		i.get_height = [](void *) -> uint32_t { return 64; };
		i.video_render = [](void *, gs_effect_t *) {};
	}
	obs_register_source(&i);
}

/* ---- the program mix ------------------------------------------------------ */

static std::mutex mixLock;
static std::vector<float> mix;
static uint64_t mixStart = 0;
static bool mixOn = false;

static void OnMix(void *, size_t, audio_data *a)
{
	std::lock_guard<std::mutex> l(mixLock);
	if (!mixOn)
		return;
	if (mix.empty())
		mixStart = a->timestamp;
	const float *f = (const float *)a->data[0];
	for (uint32_t i = 0; i < a->frames; i++)
		mix.push_back(f[i] / LEVEL);
}

static void StartMix()
{
	std::lock_guard<std::mutex> l(mixLock);
	mix.clear();
	mix.reserve(RATE * 400);
	mixOn = true;
}

static void StopMix()
{
	Sleep_(300);
	std::lock_guard<std::mutex> l(mixLock);
	mixOn = false;
}

struct Event {
	uint64_t ts;
	bool visible;
};

struct Report {
	int hidden = 0, shown = 0;
	int gaps = 0;      /* silence, then sound again, after a hide */
	int bursts = 0;    /* sound, then lower, after a show */
	double longest = 0; /* ms, of both */
	float step = 0;    /* largest change between two samples, hide */
	float stepShow = 0;
	int unfinished = 0; /* wrong level at the end */
	double fadeIn = 0; /* mean ms from 5% to 95% */
	double fadeOut = 0;
};

/* events far from each other: each one ends before the next */
static Report Analyse(const std::vector<Event> &events, float full = 1.0f)
{
	Report r;
	auto index = [](uint64_t ts) { return (size_t)((double)(ts - mixStart) * RATE / 1e9); };
	for (size_t e = 0; e < events.size(); e++) {
		const size_t from = index(events[e].ts) - 10;
		const size_t to = std::min(mix.size(), e + 1 < events.size() ? index(events[e + 1].ts) - 10 : mix.size());
		float step = 0, later = events[e].visible ? 1e9f : -1e9f;
		size_t wrong = 0, p5 = 0, p95 = 0;
		for (size_t i = from + 1; i < to; i++) {
			const float g = mix[i];
			step = std::max(step, std::fabs(g - mix[i - 1]));
			if (!p5 && (events[e].visible ? g > .05f * full : g < .95f * full))
				p5 = i;
			if (!p95 && (events[e].visible ? g > .95f * full : g < .05f * full))
				p95 = i;
		}
		/* wrong: lower than a later sample (hide), higher than a later one (show) */
		for (size_t i = to; i-- > from;) {
			if (events[e].visible) {
				wrong += mix[i] > later + 0.02f;
				later = std::min(later, mix[i]);
			} else {
				wrong += mix[i] < later - 0.02f;
				later = std::max(later, mix[i]);
			}
		}
		if (events[e].visible) {
			r.shown++;
			r.stepShow = std::max(r.stepShow, step);
			r.fadeIn += ((double)p95 - (double)p5) * 1000.0 / RATE;
			r.bursts += wrong > 0;
			r.unfinished += std::fabs(mix[to - 1] - full) > 0.01f;
		} else {
			r.hidden++;
			r.step = std::max(r.step, step);
			r.fadeOut += ((double)p95 - (double)p5) * 1000.0 / RATE;
			r.gaps += wrong > 0;
			r.unfinished += std::fabs(mix[to - 1]) > 0.01f;
		}
		r.longest = std::max(r.longest, wrong * 1000.0 / RATE);
		if (getenv("ATF_DUMP") && e < 6) {
			printf("    event %zu %s:", e, events[e].visible ? "show" : "hide");
			for (size_t i = from; i < std::min(to, from + RATE / 5); i += 480)
				printf(" %.2f", mix[i]);
			printf("\n");
		}
	}
	r.fadeIn /= std::max(1, r.shown);
	r.fadeOut /= std::max(1, r.hidden);
	return r;
}

static void Print(const char *name, const Report &r)
{
	printf("%-28s %3d hidden: %3d gaps, max step %.3f, fade %3.0f ms | %3d shown: %3d bursts, max step %.3f, "
	       "fade %3.0f ms | worst %.1f ms, wrong end %d\n",
	       name, r.hidden, r.gaps, r.step, r.fadeOut, r.shown, r.bursts, r.stepShow, r.fadeIn, r.longest,
	       r.unfinished);
}

/* ---- helpers -------------------------------------------------------------- */

static void SetTransitions(obs_sceneitem_t *item, uint32_t ms, const char *id = "fade_transition")
{
	for (bool show : {true, false}) {
		obs_source_t *t = obs_source_create_private(id, show ? "show" : "hide", nullptr);
		CHECK(t);
		obs_sceneitem_set_transition(item, show, t);
		obs_sceneitem_set_transition_duration(item, show, ms);
		obs_source_release(t);
	}
}

static Report Toggle(obs_sceneitem_t *item, int pairs, int pauseFrom = 190, int pauseTo = 260)
{
	std::vector<Event> events;
	StartMix();
	Sleep_(300);
	for (int i = 0; i < pairs * 2; i++) {
		const bool visible = i % 2;
		/* anywhere in a block, not only where the sleep ends */
		const uint64_t until = os_gettime_ns() + Random(0, 1000000);
		while (os_gettime_ns() < until)
			;
		events.push_back({os_gettime_ns(), visible});
		obs_sceneitem_set_visible(item, visible);
		Sleep_(Random(pauseFrom, pauseTo));
	}
	StopMix();
	return Analyse(events);
}

static bool ResetVideo()
{
	obs_video_info vi = {};
	vi.graphics_module = "libobs-d3d11";
	/* at a low frame rate the picture ends its transition after the sound */
	vi.fps_num = getenv("ATF_FPS") ? atoi(getenv("ATF_FPS")) : 25;
	vi.fps_den = 1;
	vi.base_width = vi.output_width = 320;
	vi.base_height = vi.output_height = 180;
	vi.output_format = VIDEO_FORMAT_NV12;
	vi.colorspace = VIDEO_CS_709;
	vi.range = VIDEO_RANGE_PARTIAL;
	vi.gpu_conversion = true;
	vi.scale_type = OBS_SCALE_BICUBIC;
	return obs_reset_video(&vi) == OBS_VIDEO_SUCCESS;
}

static bool OpenModule(const std::string &dll, const std::string &data)
{
	obs_module_t *m = nullptr;
	return obs_open_module(&m, dll.c_str(), data.c_str()) == MODULE_SUCCESS && obs_init_module(m);
}

/* ---- tests ---------------------------------------------------------------- */

/* the canvas has a reference to its scenes too, until they are removed */
static void DeleteScene(obs_scene_t *scene)
{
	obs_source_remove(obs_scene_get_source(scene));
	obs_scene_release(scene);
}

/* what a scene on air needs */
struct Stage {
	obs_scene_t *scene;
	obs_source_t *level, *silence;
	obs_sceneitem_t *item = nullptr;

	explicit Stage(const char *id = "test_level", bool withItem = true)
	{
		scene = obs_scene_create("stage");
		level = obs_source_create(id, "level", nullptr, nullptr);
		/* something else that always plays, as in a real scene */
		obs_data_t *d = obs_data_create();
		obs_data_set_bool(d, "silent", true);
		silence = obs_source_create("test_mic", "silence", d, nullptr);
		obs_data_release(d);
		obs_scene_add(scene, silence);
		if (withItem)
			item = obs_scene_add(scene, level);
	}
	void Show()
	{
		obs_set_output_source(0, obs_scene_get_source(scene));
		Sleep_(500);
	}
	~Stage()
	{
		obs_set_output_source(0, nullptr);
		Sleep_(200);
		/* every reference taken must have been given back */
		if (obs_source_showing(level) || obs_source_active(level))
			printf("  the source is still active\n");
		CHECK(!obs_source_showing(level) && !obs_source_active(level));
		obs_source_release(level);
		obs_source_release(silence);
		DeleteScene(scene);
		Sleep_(100);
	}
};

static bool compare = true;

/* off to see the defects (only printed), on to check that they are gone */
static void OffAndOn(const char *name, obs_sceneitem_t *item, int n, uint32_t ms = 100)
{
	char title[80];
	if (compare) {
		SetEnabled(false);
		snprintf(title, sizeof(title), "%s, OFF", name);
		Print(title, Toggle(item, n));
	}
	SetEnabled(true);
	snprintf(title, sizeof(title), "%s, on", name);
	const Report r = Toggle(item, n);
	Print(title, r);
	CHECK(r.gaps == 0 && r.bursts == 0 && r.unfinished == 0);
	/* the fade starts at the next block: at most a block of it is skipped */
	const float step = 1024.0f / RATE * 1000 / ms + 0.01f;
	CHECK(r.step <= step && r.stepShow <= step);
	CHECK(r.fadeIn > ms * 0.6 && r.fadeOut > ms * 0.6);
}

static void TestTone(int n)
{
	Stage s;
	SetTransitions(s.item, 100);
	s.Show();
	OffAndOn("tone", s.item, n);
}

static void TestAlone(int n)
{
	Stage s;
	obs_sceneitem_remove(obs_scene_find_source(s.scene, "silence"));
	SetTransitions(s.item, 100);
	s.Show();
	OffAndOn("alone in the scene", s.item, n);
}

static void TestMic(int n)
{
	Stage s("test_mic");
	SetTransitions(s.item, 100);
	s.Show();
	OffAndOn("audio only", s.item, n);
}

static void TestGroup(int n)
{
	Stage s("test_level", false);
	obs_sceneitem_t *group = obs_scene_add_group(s.scene, "group");
	obs_scene_t *inside = obs_sceneitem_group_get_scene(group);
	obs_sceneitem_t *item = obs_scene_add(inside, s.level);
	SetTransitions(item, 100);
	s.Show();
	OffAndOn("item in a group", item, n);
	for (bool show : {true, false})
		obs_sceneitem_set_transition(item, show, nullptr);
	SetTransitions(group, 100);
	OffAndOn("whole group", group, n);
}

static void TestNested(int n)
{
	Stage s("test_level", false);
	obs_scene_t *inside = obs_scene_create("inside");
	obs_sceneitem_t *item = obs_scene_add(inside, s.level);
	obs_sceneitem_t *nested = obs_scene_add(s.scene, obs_scene_get_source(inside));
	SetTransitions(item, 100);
	SetTransitions(nested, 100);
	s.Show();
	OffAndOn("item of a nested scene", item, n);
	OffAndOn("whole nested scene", nested, n);
	obs_sceneitem_remove(nested);
	DeleteScene(inside);
}

/* as the scene on air in studio mode: no signal when it is created */
static void TestPrivate(int n)
{
	Stage s;
	SetTransitions(s.item, 100);
	SetEnabled(true);
	obs_scene_t *copy = obs_scene_duplicate(s.scene, "stage", OBS_SCENE_DUP_PRIVATE_REFS);
	obs_sceneitem_t *item = obs_scene_find_source(copy, "level");
	SetTransitions(item, 100);
	obs_set_output_source(0, obs_scene_get_source(copy));
	Sleep_(500);
	OffAndOn("private copy (studio mode)", item, n);
	obs_set_output_source(0, nullptr);
	obs_scene_release(copy);
}

/* the same source in two nested scenes: it is hidden in one only */
static void TestTwice(int n)
{
	Stage s("test_level", false);
	obs_scene_t *a = obs_scene_create("a"), *b = obs_scene_create("b");
	obs_sceneitem_t *item = obs_scene_add(a, s.level);
	obs_scene_add(b, s.level);
	obs_sceneitem_t *ia = obs_scene_add(s.scene, obs_scene_get_source(a));
	obs_sceneitem_t *ib = obs_scene_add(s.scene, obs_scene_get_source(b));
	SetTransitions(item, 100);
	s.Show();
	for (bool on : {false, true}) {
		SetEnabled(on);
		Toggle(item, n);
		std::lock_guard<std::mutex> l(mixLock);
		const auto m = std::minmax_element(mix.begin(), mix.end());
		printf("same source in two scenes, %s: level from %.3f to %.3f\n", on ? "on" : "OFF", *m.first,
		       *m.second);
		if (on)
			CHECK(*m.first > 0.999f && *m.second < 1.001f);
	}
	obs_sceneitem_remove(ia);
	obs_sceneitem_remove(ib);
	DeleteScene(a);
	DeleteScene(b);
}

/* hidden while the scene is not on air, that goes on air during the fade or
 * after it: the item must never be louder than the fade */
static void TestOffAir(int n)
{
	Stage s;
	SetTransitions(s.item, 100);
	obs_scene_t *other = obs_scene_create("other");
	obs_scene_add(other, s.silence);
	for (bool on : {false, true}) {
		if (!on && !compare)
			continue;
		SetEnabled(on);
		int loud = 0;
		double worst = 0;
		for (int i = 0; i < n; i++) {
			s.Show();
			obs_set_output_source(0, obs_scene_get_source(other));
			Sleep_(100);
			const uint64_t hidden = os_gettime_ns();
			obs_sceneitem_set_visible(s.item, false);
			Sleep_(Random(20, 160));
			StartMix();
			obs_set_output_source(0, obs_scene_get_source(s.scene));
			Sleep_(50);
			StopMix();
			double over = 0;
			for (size_t k = 0; k < mix.size(); k++) {
				const double ms = ((double)mixStart - (double)hidden) / 1e6 + k * 1000.0 / RATE;
				/* on air at the right moment: at most two blocks at full level */
				const double fade = ms < 43 ? 1 : std::max(0.0, 1 - ms / 100);
				over = std::max(over, mix[k] - fade);
			}
			loud += over > 0.02;
			worst = std::max(worst, over);
			obs_sceneitem_set_visible(s.item, true);
			Sleep_(150);
		}
		printf("hidden off air, %s: %d of %d too loud, by %.3f\n", on ? "on" : "OFF", loud, n, worst);
		if (on)
			CHECK(loud == 0);
	}
	DeleteScene(other);
}

/* two scenes swapped in the middle of a transition, by a scene transition */
static void TestSceneChange(int n)
{
	Stage s;
	SetTransitions(s.item, 100);
	obs_scene_t *other = obs_scene_create("other");
	obs_scene_add(other, s.silence);
	obs_source_t *fade = obs_source_create_private("fade_transition", "scenes", nullptr);
	SetEnabled(true);
	obs_transition_set(fade, obs_scene_get_source(s.scene));
	obs_set_output_source(0, fade);
	Sleep_(500);
	int wrong = 0;
	for (int i = 0; i < n * 2; i++) {
		const bool visible = i % 2;
		obs_sceneitem_set_visible(s.item, visible);
		Sleep_(Random(0, 110));
		obs_transition_start(fade, OBS_TRANSITION_MODE_AUTO, 100, obs_scene_get_source(other));
		Sleep_(Random(0, 200));
		obs_transition_start(fade, OBS_TRANSITION_MODE_AUTO, 100, obs_scene_get_source(s.scene));
		Sleep_(250);
		StartMix();
		Sleep_(60);
		StopMix();
		wrong += mix.empty() || std::fabs(mix.back() - (visible ? 1.0f : 0.0f)) > 0.01f;
	}
	printf("scene change: %d of %d wrong at the end\n", wrong, n * 2);
	CHECK(wrong == 0);
	obs_set_output_source(0, nullptr);
	obs_transition_clear(fade);
	obs_source_release(fade);
	DeleteScene(other);
}

/* as fast as possible, from two threads; after each burst the state must be right */
static void TestFast(int n, bool on)
{
	Stage s;
	SetTransitions(s.item, 60);
	s.Show();
	SetEnabled(on);
	int wrong = 0;
	for (int i = 0; i < n; i++) {
		auto burst = [&](int seed) {
			std::mt19937 r(seed);
			for (int k = 0; k < 40; k++) {
				obs_sceneitem_set_visible(s.item, k % 2);
				if (r() % 3)
					Sleep_(r() % 45);
			}
		};
		burst(i);
		const bool visible = i % 2;
		obs_sceneitem_set_visible(s.item, visible);
		Sleep_(200);
		StartMix();
		Sleep_(60);
		StopMix();
		const float level = mix.empty() ? -1 : mix.back();
		if (std::fabs(level - (visible ? 1.0f : 0.0f)) > 0.01f)
			wrong++;
	}
	printf("very fast, %s: %d of %d wrong at the end\n", on ? "on" : "OFF", wrong, n);
	if (on)
		CHECK(wrong == 0);
	obs_sceneitem_set_visible(s.item, true);
	Sleep_(300);
}

/* items added, hidden and removed while the transition runs; the plugin is
 * turned on and off in the meantime */
static void TestRemove(int n)
{
	Stage s("test_level", false);
	s.Show();
	std::atomic<bool> stop{false};
	std::thread flip([&] {
		std::mt19937 r(7);
		for (bool on = false; !stop; on = !on) {
			SetEnabled(on);
			Sleep_(r() % 40);
		}
	});
	for (int i = 0; i < n * 5; i++) {
		obs_sceneitem_t *item = obs_scene_add(s.scene, s.level);
		SetTransitions(item, 60);
		Sleep_(Random(0, 60));
		obs_sceneitem_set_visible(item, false);
		Sleep_(Random(0, 80));
		if (i % 2) {
			obs_sceneitem_set_visible(item, true);
			Sleep_(Random(0, 80));
		}
		obs_sceneitem_remove(item);
	}
	stop = true;
	flip.join();
	SetEnabled(true);
	printf("removed during the transition: %d\n", n * 5);
}

static void TestMedia(int n, const char *file)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "local_file", file);
	obs_data_set_bool(d, "looping", true);
	obs_data_set_bool(d, "restart_on_activate", false);
	Stage s("test_level", false);
	obs_source_t *media = obs_source_create("ffmpeg_source", "media", d, nullptr);
	obs_data_release(d);
	obs_sceneitem_t *item = obs_scene_add(s.scene, media);
	SetTransitions(item, 100);
	s.Show();
	OffAndOn("media source", item, n);
	obs_sceneitem_remove(item);
	obs_source_release(media);
}

static size_t Memory()
{
	PROCESS_MEMORY_COUNTERS_EX m = {};
	m.cb = sizeof(m);
	GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof(m));
	return m.PrivateUsage;
}

/* minutes of hides and shows on many items at once */
static void TestSoak(int minutes)
{
	Stage s;
	SetEnabled(true);
	std::vector<obs_sceneitem_t *> items = {s.item};
	std::vector<obs_source_t *> sources;
	for (int i = 0; i < 9; i++) {
		sources.push_back(obs_source_create(i % 2 ? "test_mic" : "test_level",
						    ("more " + std::to_string(i)).c_str(), nullptr, nullptr));
		items.push_back(obs_scene_add(s.scene, sources.back()));
	}
	for (auto *item : items)
		SetTransitions(item, 150);
	s.Show();
	const uint64_t start = os_gettime_ns();
	uint64_t report = start;
	long long toggles = 0;
	int stuck = 0;
	while (os_gettime_ns() - start < (uint64_t)minutes * 60000000000ULL) {
		for (int i = 0; i < 100; i++) {
			auto *item = items[Random(0, (int)items.size() - 1)];
			obs_sceneitem_set_visible(item, !obs_sceneitem_visible(item));
			toggles++;
			Sleep_(Random(0, 60));
		}
		Sleep_(400);
		float expected = 0;
		for (auto *item : items)
			expected += obs_sceneitem_visible(item);
		StartMix();
		Sleep_(60);
		StopMix();
		if (mix.empty() || std::fabs(mix.back() - expected) > 0.01f)
			stuck++;
		if (os_gettime_ns() >= report) {
			long h, w;
			GetCounters(&h, &w);
			printf("%4d min: %lld toggles, corrected %ld + %ld, wrong %d, blocks %ld, private %.1f MB\n",
			       (int)((os_gettime_ns() - start) / 60000000000ULL), toggles, h, w, stuck, bnum_allocs(),
			       Memory() / 1048576.0);
			report += 300000000000ULL;
		}
	}
	CHECK(stuck == 0);
	for (auto *item : items)
		obs_sceneitem_remove(item);
	for (auto *source : sources)
		obs_source_release(source);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 5)
		return 2;
	const std::string obsDir = argv[3], test = argv[4];
	const int n = argc > 5 ? atoi(argv[5]) : 200;
	wchar_t dir[MAX_PATH];
	GetCurrentDirectoryW(MAX_PATH, dir);
	AddDllDirectory(dir);
	timeBeginPeriod(1);
	if (getenv("ATF_SEED"))
		rng.seed(atoi(getenv("ATF_SEED")));
	SetUnhandledExceptionFilter(OnCrash);
	base_set_log_handler(
		[](int level, const char *f, va_list a, void *) {
			char buf[2048];
			vsnprintf(buf, sizeof(buf), f, a);
			if (level <= LOG_WARNING || strstr(buf, "audio-transition-fix") || getenv("ATF_LOG"))
				printf("  log: %s\n", buf);
			if (strstr(buf, "Double destroy")) {
				CONTEXT c;
				RtlCaptureContext(&c);
				PrintStack(&c);
			}
		},
		nullptr);
	if (!obs_startup("en-US", nullptr, nullptr))
		return 2;
	obs_audio_info ai = {RATE, SPEAKERS_STEREO};
	obs_reset_audio(&ai);
	if (!ResetVideo())
		return 2;
	RegisterLevel("test_level", true);
	RegisterLevel("test_mic", false);
	for (const char *m : {"obs-transitions", "obs-ffmpeg"})
		CHECK(OpenModule(obsDir + "/core/" + m + "/" + m + ".dll", obsDir + "/core/" + m + "/data"));
	if (getenv("ATF_NO_PLUGIN")) {
		/* what does libobs do by itself? */
		SetEnabled = [](bool) {};
		GetCounters = [](long *h, long *s) { *h = *s = 0; };
	} else {
		CHECK(OpenModule(argv[1], argv[2]));
		HMODULE dll = GetModuleHandleA("audio-transition-fix.dll");
		SetEnabled = (void (*)(bool))GetProcAddress(dll, "atf_set_enabled");
		GetCounters = (void (*)(long *, long *))GetProcAddress(dll, "atf_get_counters");
		if (!SetEnabled || !GetCounters)
			return 2;
	}
	void (*onVideo)(void *, video_data *) = [](void *, video_data *) {};
	obs_add_raw_video_callback(nullptr, onVideo, nullptr);
	obs_add_raw_audio_callback(0, nullptr, OnMix, nullptr);

	compare = !getenv("ATF_ONLY_ON");
	const bool all = test == "all";
	if (all || test == "tone")
		TestTone(n);
	if (all || test == "alone")
		TestAlone(n);
	if (all || test == "mic")
		TestMic(n);
	if (all || test == "group")
		TestGroup(n);
	if (all || test == "nested")
		TestNested(n);
	if (all || test == "private")
		TestPrivate(n);
	if (all || test == "twice")
		TestTwice(n);
	if (all || test == "offair")
		TestOffAir(n);
	if (all || test == "scenes")
		TestSceneChange(n);
	if (all || test == "fast") {
		if (compare)
			TestFast(n, false);
		TestFast(n, true);
	}
	if (all || test == "remove")
		TestRemove(n);
	if (test == "media" && argc > 6)
		TestMedia(n, argv[6]);
	if (test == "soak")
		TestSoak(n);

	obs_remove_raw_audio_callback(0, OnMix, nullptr);
	obs_remove_raw_video_callback(onVideo, nullptr);
	obs_shutdown();
	/* the libobs of OBS 33.1 may leave a few blocks by itself: compare with ATF_NO_PLUGIN */
	printf("leaks: %ld, failures: %d\n", bnum_allocs(), fails);
	return fails;
}
