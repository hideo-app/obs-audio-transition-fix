// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Transition Fix - OBS Studio plugin
// Copyright (C) 2026 Gabriele C.

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QAction>

#include "audio-hook.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("audio-transition-fix", "en-US")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "Audio Transition Fix";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return obs_module_text("Module.Description");
}

/* also used by the tests */
MODULE_EXPORT void atf_set_enabled(bool enabled)
{
	atf_hook_enable(enabled);
}

MODULE_EXPORT void atf_get_counters(long *hidden, long *shown)
{
	atf_hook_counters(hidden, shown);
}

static bool LoadEnabled()
{
	char *path = obs_module_config_path("settings.json");
	obs_data_t *d = path ? obs_data_create_from_json_file_safe(path, "bak") : nullptr;
	bfree(path);
	if (!d)
		return true;
	obs_data_set_default_bool(d, "enabled", true);
	const bool enabled = obs_data_get_bool(d, "enabled");
	obs_data_release(d);
	return enabled;
}

static void SaveEnabled(bool enabled)
{
	char *dir = obs_module_config_path("");
	if (dir)
		os_mkdirs(dir);
	bfree(dir);

	char *path = obs_module_config_path("settings.json");
	obs_data_t *d = obs_data_create();
	obs_data_set_bool(d, "enabled", enabled);
	if (!path || !obs_data_save_json_safe(d, path, "tmp", "bak"))
		blog(LOG_WARNING, "[audio-transition-fix] cannot save the settings");
	obs_data_release(d);
	bfree(path);
}

static void AddMenuItem(bool available, bool enabled)
{
	auto *action = static_cast<QAction *>(
		obs_frontend_add_tools_menu_qaction(obs_module_text(available ? "Menu.Fix" : "Menu.WrongVersion")));
	if (!action)
		return;
	if (!available) {
		action->setEnabled(false);
		return;
	}
	action->setCheckable(true);
	action->setChecked(enabled);
	QObject::connect(action, &QAction::toggled, action, [](bool checked) {
		atf_hook_enable(checked);
		SaveEnabled(checked);
		blog(LOG_INFO, "[audio-transition-fix] turned %s", checked ? "on" : "off");
	});
}

bool obs_module_load(void)
{
	const bool available = atf_hook_init();
	const bool enabled = available && LoadEnabled();
	if (enabled)
		atf_hook_enable(true);
	AddMenuItem(available, enabled);
	blog(LOG_INFO, "[audio-transition-fix] version %s, %s", PLUGIN_VERSION,
	     !available ? "not available" : enabled ? "on" : "off");
	return true;
}

void obs_module_unload(void)
{
	long hidden = 0, shown = 0;
	atf_hook_free();
	atf_hook_counters(&hidden, &shown);
	blog(LOG_INFO, "[audio-transition-fix] corrected: %ld hidden, %ld shown", hidden, shown);
}
