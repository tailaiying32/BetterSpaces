#ifndef EVENT_SERIALIZE_H
#define EVENT_SERIALIZE_H

#include <ApplicationServices/ApplicationServices.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool valid;
    uint64_t timestamp;
    uint64_t sender_id;
    uint32_t event_count;
    uint8_t phase;
    uint16_t gesture_motion;
    uint16_t gesture_flavor;
    uint32_t swipe_mask;
    double position_x;
    double position_y;
    double swipe_progress;
    bool has_velocity;
    double velocity_x;
    double velocity_y;
} SGIOHIDSwipeInfo;

// Parses the embedded IOHID payload (tag 4205) from a real or synthetic DockControl CGEvent.
bool sg_parse_iohid_swipe_event(CGEventRef event, SGIOHIDSwipeInfo *out_info);

// Augments a synthetic dock-swipe CGEvent with the raw IOHID payload required on macOS 27+.
// If sender_id, swipe_mask, or gesture_flavor are non-zero, preserves them in the payload.
// Caller owns the returned CGEventRef.
CGEventRef sg_augment_dock_swipe_event(CGEventRef event,
                                       uint64_t sender_id,
                                       uint32_t swipe_mask,
                                       uint16_t gesture_flavor,
                                       bool include_velocity_override,
                                       bool force_no_velocity);

// Returns true when running on macOS 27 or later.
bool sg_requires_event_augmentation(void);

#endif /* EVENT_SERIALIZE_H */
