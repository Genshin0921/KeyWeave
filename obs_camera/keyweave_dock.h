#pragma once
#include <obs.hpp>
#include <string>

obs_properties_t *keyweave_camera_schema();
obs_data_t *keyweave_camera_settings(obs_source_t *source);
void keyweave_camera_apply(obs_source_t *source,obs_data_t *patch);
std::string keyweave_camera_status(obs_source_t *source);
void keyweave_camera_calibrate(obs_source_t *source);
void keyweave_register_dock(const char *camera_id);
void keyweave_remove_dock();
