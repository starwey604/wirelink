/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_GENERATED_CONTROL_H
#define WIRELINK_GENERATED_CONTROL_H

#if !defined(__cplusplus)
#include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <wirelink/codec.h>
#include <wirelink/version.h>

#if WIRELINK_VERSION_MAJOR != 1 || WIRELINK_VERSION_MINOR < 0
#error "Generated code requires Wirelink 1.x (minimum 1.0.0)"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t joint_mode_t;
#define DISABLED INT32_C(0)
#define MIT INT32_C(1)

typedef struct joint_command joint_command_t;
typedef struct arm_command arm_command_t;

struct joint_command {
  bool has_position_bits;
  uint32_t position_bits;
  bool has_velocity_bits;
  uint32_t velocity_bits;
  bool has_torque_bits;
  uint32_t torque_bits;
  bool has_kp_bits;
  uint32_t kp_bits;
  bool has_kd_bits;
  uint32_t kd_bits;
  bool has_mode;
  joint_mode_t mode;
};

struct arm_command {
  joint_command_t *joints;
  size_t joints_count;
  size_t joints_capacity;
  bool has_sequence;
  uint64_t sequence;
  bool has_source;
  wl_codec_string_t source;
  bool has_extension;
  wl_codec_bytes_t extension;
};

#define JOINT_COMMAND_MESSAGE_ID 2U
#define JOINT_COMMAND_CODEC_PROFILE 1U
#define JOINT_COMMAND_CODEC_FORMAT "schema-v1"
#define JOINT_COMMAND_HAS_MAX_ENCODED_SIZE 1
#define JOINT_COMMAND_MAX_ENCODED_SIZE UINT64_C(31)
void joint_command_clear(joint_command_t *value);
size_t joint_command_encoded_size(const joint_command_t *value);
wl_codec_status_t joint_command_encode(const joint_command_t *value, uint8_t *out, size_t out_capacity, size_t *out_length);
wl_codec_status_t joint_command_decode(const uint8_t *input, size_t input_length, joint_command_t *out);

#define ARM_COMMAND_MESSAGE_ID 16U
#define ARM_COMMAND_CODEC_PROFILE 1U
#define ARM_COMMAND_CODEC_FORMAT "schema-v1"
#define ARM_COMMAND_HAS_MAX_ENCODED_SIZE 0
void arm_command_clear(arm_command_t *value);
size_t arm_command_encoded_size(const arm_command_t *value);
wl_codec_status_t arm_command_encode(const arm_command_t *value, uint8_t *out, size_t out_capacity, size_t *out_length);
wl_codec_status_t arm_command_decode(const uint8_t *input, size_t input_length, arm_command_t *out);

#ifdef __cplusplus
}
#endif

#endif
