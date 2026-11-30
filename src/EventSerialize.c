// Based in part on InstantSpaceSwitcher (MIT License, Copyright jurplel):
// macOS 27 IOHID tag-4205 binary serialization layout for synthetic dock-swipe CGEvents.

#include "EventSerialize.h"

#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#pragma pack(push, 1)

typedef struct {
    uint32_t size;
    uint32_t type;
    uint32_t options;
    uint8_t depth;
    uint8_t reserved[3];
} IOHIDEventBase;

typedef struct {
    IOHIDEventBase base;
    int32_t position_x;
    int32_t position_y;
    int32_t position_z;
    uint32_t swipe_mask;
    uint16_t gesture_motion;
    uint16_t gesture_flavor;
    int32_t swipe_progress;
} IOHIDFluidTouchGestureData;

typedef struct {
    IOHIDEventBase base;
    int32_t velocity_x;
    int32_t velocity_y;
    int32_t velocity_z;
} IOHIDVelocityEventData;

typedef struct {
    uint64_t timestamp;
    uint64_t sender_id;
    uint32_t options;
    uint32_t attribute_length;
    uint32_t event_count;
} IOHIDSystemQueueElementHeader;

#pragma pack(pop)

_Static_assert(sizeof(IOHIDEventBase) == 16, "unexpected IOHID event base layout");
_Static_assert(sizeof(IOHIDFluidTouchGestureData) == 40, "unexpected IOHID fluid gesture layout");
_Static_assert(sizeof(IOHIDVelocityEventData) == 28, "unexpected IOHID velocity layout");
_Static_assert(sizeof(IOHIDSystemQueueElementHeader) == 28, "unexpected IOHID queue header layout");

static const uint32_t kIOHIDEventTypeVelocity = 9;
static const uint32_t kIOHIDEventTypeFluidTouchGesture = 23;
static const uint16_t kIOHIDGestureFlavorDockPrimary = 3;
static const uint16_t kCGEventTagIOHIDPayload = 4205;

static int32_t sg_double_to_fixed1616(double val) {
    if (val > 32767.0) val = 32767.0;
    if (val < -32767.0) val = -32767.0;
    int32_t fixed = (int32_t)(val * 65536.0);
    if (fixed == 0 && val != 0.0) {
        return val > 0.0 ? 1 : -1;
    }
    return fixed;
}

static double sg_fixed1616_to_double(int32_t val) {
    return (double)val / 65536.0;
}

bool sg_parse_iohid_swipe_event(CGEventRef event, SGIOHIDSwipeInfo *out_info) {
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));
    if (!event) return false;

    CFDataRef data = CGEventCreateData(kCFAllocatorDefault, event);
    if (!data) return false;

    const uint8_t *bytes = CFDataGetBytePtr(data);
    CFIndex length = CFDataGetLength(data);
    if (length < 4 + 4 + (CFIndex)sizeof(IOHIDSystemQueueElementHeader) ||
        bytes[0] != 0 || bytes[1] != 0 || bytes[2] != 0 || bytes[3] != 2) {
        CFRelease(data);
        return false;
    }

    // Scan for the 4-byte TLV header [len_hi, len_lo, 0x10, 0x6D] (tag 4205)
    // followed by a valid IOHIDSystemQueueElementHeader containing a FluidTouchGesture event.
    bool found = false;
    for (CFIndex pos = 4; pos + 4 + (CFIndex)sizeof(IOHIDSystemQueueElementHeader) <= length; pos++) {
        uint16_t tag = (uint16_t)(((uint16_t)bytes[pos + 2] << 8) | bytes[pos + 3]);
        if (tag != kCGEventTagIOHIDPayload) continue;

        uint16_t payload_len = (uint16_t)(((uint16_t)bytes[pos] << 8) | bytes[pos + 1]);
        if (payload_len < sizeof(IOHIDSystemQueueElementHeader) + sizeof(IOHIDEventBase)) continue;
        if (pos + 4 + (CFIndex)payload_len > length) continue;

        const uint8_t *payload = bytes + pos + 4;
        IOHIDSystemQueueElementHeader hdr;
        memcpy(&hdr, payload, sizeof(hdr));

        if (hdr.event_count == 0 || hdr.event_count > 32) continue;
        size_t offset = sizeof(IOHIDSystemQueueElementHeader) + (size_t)hdr.attribute_length;
        if (offset >= payload_len) continue;

        bool saw_fluid = false;
        SGIOHIDSwipeInfo parsed;
        memset(&parsed, 0, sizeof(parsed));
        parsed.timestamp = hdr.timestamp;
        parsed.sender_id = hdr.sender_id;
        parsed.event_count = hdr.event_count;

        for (uint32_t i = 0; i < hdr.event_count && offset + sizeof(IOHIDEventBase) <= payload_len; i++) {
            IOHIDEventBase base;
            memcpy(&base, payload + offset, sizeof(base));
            if (base.size < sizeof(IOHIDEventBase) || offset + base.size > payload_len) {
                saw_fluid = false;
                break;
            }
            if (base.type == kIOHIDEventTypeFluidTouchGesture &&
                base.size >= sizeof(IOHIDFluidTouchGestureData)) {
                IOHIDFluidTouchGestureData fluid;
                memcpy(&fluid, payload + offset, sizeof(fluid));
                parsed.phase = (uint8_t)((fluid.base.options >> 24) & 0xFF);
                parsed.position_x = sg_fixed1616_to_double(fluid.position_x);
                parsed.position_y = sg_fixed1616_to_double(fluid.position_y);
                parsed.swipe_mask = fluid.swipe_mask;
                parsed.gesture_motion = fluid.gesture_motion;
                parsed.gesture_flavor = fluid.gesture_flavor;
                parsed.swipe_progress = sg_fixed1616_to_double(fluid.swipe_progress);
                saw_fluid = true;
            } else if (base.type == kIOHIDEventTypeVelocity &&
                       base.size >= sizeof(IOHIDVelocityEventData)) {
                IOHIDVelocityEventData vel;
                memcpy(&vel, payload + offset, sizeof(vel));
                parsed.has_velocity = true;
                parsed.velocity_x = sg_fixed1616_to_double(vel.velocity_x);
                parsed.velocity_y = sg_fixed1616_to_double(vel.velocity_y);
            }
            offset += base.size;
        }

        if (saw_fluid) {
            parsed.valid = true;
            *out_info = parsed;
            found = true;
            break;
        }
    }

    CFRelease(data);
    return found;
}

static uint8_t *sg_generate_iohid_payload(CGEventRef event,
                                          uint64_t sender_id,
                                          uint32_t swipe_mask_override,
                                          uint16_t gesture_flavor_override,
                                          bool include_velocity_override,
                                          bool force_no_velocity,
                                          size_t *out_length) {
    int64_t phase = CGEventGetIntegerValueField(event, (CGEventField)132);
    int64_t motion = CGEventGetIntegerValueField(event, (CGEventField)123);
    double progress = CGEventGetDoubleValueField(event, (CGEventField)124);
    double pos_x = CGEventGetDoubleValueField(event, (CGEventField)125);
    double pos_y = CGEventGetDoubleValueField(event, (CGEventField)126);
    double vel_x = CGEventGetDoubleValueField(event, (CGEventField)129);
    double vel_y = CGEventGetDoubleValueField(event, (CGEventField)130);
    int64_t swipe_mask = swipe_mask_override != 0
        ? (int64_t)swipe_mask_override
        : CGEventGetIntegerValueField(event, (CGEventField)115);

    bool include_velocity = !force_no_velocity &&
        (include_velocity_override || vel_x != 0.0 || vel_y != 0.0 || phase == 4);
    uint32_t event_count = include_velocity ? 2 : 1;
    size_t payload_length = sizeof(IOHIDSystemQueueElementHeader) + sizeof(IOHIDFluidTouchGestureData);
    if (include_velocity) {
        payload_length += sizeof(IOHIDVelocityEventData);
    }

    uint8_t *payload = (uint8_t *)malloc(payload_length);
    if (!payload) return NULL;
    memset(payload, 0, payload_length);

    IOHIDSystemQueueElementHeader *header = (IOHIDSystemQueueElementHeader *)payload;
    uint64_t timestamp = CGEventGetTimestamp(event);
    if (timestamp == 0) {
        timestamp = mach_absolute_time();
    }
    header->timestamp = timestamp;
    header->sender_id = sender_id;
    header->options = 0;
    header->attribute_length = 0;
    header->event_count = event_count;

    IOHIDFluidTouchGestureData *fluid =
        (IOHIDFluidTouchGestureData *)(payload + sizeof(IOHIDSystemQueueElementHeader));
    fluid->base.size = sizeof(IOHIDFluidTouchGestureData);
    fluid->base.type = kIOHIDEventTypeFluidTouchGesture;
    fluid->base.options = (uint32_t)((phase & 0xFF) << 24);
    fluid->base.depth = 0;
    fluid->position_x = sg_double_to_fixed1616(pos_x);
    fluid->position_y = sg_double_to_fixed1616(pos_y);
    fluid->position_z = 0;
    fluid->swipe_mask = (uint32_t)swipe_mask;
    fluid->gesture_motion = (uint16_t)motion;
    fluid->gesture_flavor = gesture_flavor_override != 0
        ? gesture_flavor_override
        : kIOHIDGestureFlavorDockPrimary;
    fluid->swipe_progress = sg_double_to_fixed1616(progress);

    if (include_velocity) {
        IOHIDVelocityEventData *velocity =
            (IOHIDVelocityEventData *)(payload + sizeof(IOHIDSystemQueueElementHeader) +
                                        sizeof(IOHIDFluidTouchGestureData));
        velocity->base.size = sizeof(IOHIDVelocityEventData);
        velocity->base.type = kIOHIDEventTypeVelocity;
        velocity->base.options = 0;
        velocity->base.depth = 1;
        velocity->velocity_x = sg_double_to_fixed1616(vel_x);
        velocity->velocity_y = sg_double_to_fixed1616(vel_y);
        velocity->velocity_z = 0;
    }

    *out_length = payload_length;
    return payload;
}

CGEventRef sg_augment_dock_swipe_event(CGEventRef event,
                                       uint64_t sender_id,
                                       uint32_t swipe_mask,
                                       uint16_t gesture_flavor,
                                       bool include_velocity_override,
                                       bool force_no_velocity) {
    if (!event) return NULL;

    CFDataRef data = CGEventCreateData(kCFAllocatorDefault, event);
    if (!data) return NULL;

    const uint8_t *bytes = CFDataGetBytePtr(data);
    CFIndex length = CFDataGetLength(data);

    if (length < 4 || bytes[0] != 0 || bytes[1] != 0 || bytes[2] != 0 || bytes[3] != 2) {
        CFRelease(data);
        return NULL;
    }

    size_t payload_length = 0;
    uint8_t *payload = sg_generate_iohid_payload(event,
                                                 sender_id,
                                                 swipe_mask,
                                                 gesture_flavor,
                                                 include_velocity_override,
                                                 force_no_velocity,
                                                 &payload_length);
    if (!payload) {
        CFRelease(data);
        return NULL;
    }

    size_t new_length = (size_t)length + 4 + payload_length;
    uint8_t *new_bytes = (uint8_t *)malloc(new_length);
    if (!new_bytes) {
        free(payload);
        CFRelease(data);
        return NULL;
    }

    memcpy(new_bytes, bytes, (size_t)length);
    new_bytes[length] = (uint8_t)((payload_length >> 8) & 0xFF);
    new_bytes[length + 1] = (uint8_t)(payload_length & 0xFF);
    new_bytes[length + 2] = (uint8_t)((kCGEventTagIOHIDPayload >> 8) & 0xFF);
    new_bytes[length + 3] = (uint8_t)(kCGEventTagIOHIDPayload & 0xFF);
    memcpy(new_bytes + length + 4, payload, payload_length);

    free(payload);
    CFRelease(data);

    CFDataRef new_data = CFDataCreate(kCFAllocatorDefault, new_bytes, (CFIndex)new_length);
    free(new_bytes);
    if (!new_data) return NULL;

    CGEventRef result = CGEventCreateFromData(kCFAllocatorDefault, new_data);
    CFRelease(new_data);
    return result;
}

bool sg_requires_event_augmentation(void) {
    static int cached = -1;
    if (cached != -1) return cached == 1;

    char version[32] = {0};
    size_t size = sizeof(version);
    if (sysctlbyname("kern.osproductversion", version, &size, NULL, 0) != 0) {
        cached = 0;
        return false;
    }

    int major = 0;
    if (sscanf(version, "%d", &major) < 1) {
        cached = 0;
        return false;
    }

    cached = (major >= 27) ? 1 : 0;
    return cached == 1;
}
