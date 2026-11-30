#ifndef GLIDE_ENGINE_H
#define GLIDE_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

bool sg_init(const char *log_path);
void sg_destroy(void);
bool sg_is_running(void);

void sg_set_enabled(bool enabled);
bool sg_get_enabled(void);

// Apple Spring.smooth(duration:bounce:0) perceptual duration in seconds
void sg_set_spring_duration(double seconds);
double sg_get_spring_duration(void);

void sg_set_logging_enabled(bool enabled);
bool sg_get_logging_enabled(void);

void sg_notify_active_space_changed(void);

#endif /* GLIDE_ENGINE_H */
