// SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
// SPDX-License-Identifier: GPL-3.0-only
/* config.hpp - Kconfig and version wrappers (SPEC-002, module "app").
 *
 * Single place where the Kconfig options (src/Kconfig.projbuild) and the
 * generated version string are turned into typed C++ constants, so no module
 * scatters CONFIG_ macros or magic numbers (NFR-000-08). ESP-IDF-facing by
 * design: the host unit tests never include this header (SPEC-012).
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "sdkconfig.h"
#include "version_gen.h"

namespace config {

/* --- Version and identity (REQ-002-04/07/08) ------------------------------- */
constexpr const char *kVersion = FW_VERSION_STRING;
constexpr const char *kHostname = CONFIG_APP_HOSTNAME;

/* --- SSH server (SPEC-006/007) --------------------------------------------- */
constexpr std::uint16_t kSshPort = static_cast<std::uint16_t>(CONFIG_APP_SSH_PORT);
constexpr const char *kSshUser = CONFIG_APP_SSH_USER;
constexpr const char *kSeedKeys = CONFIG_APP_SSH_ROOT_KEY;
constexpr std::size_t kCmdMaxLen = static_cast<std::size_t>(CONFIG_APP_SSH_CMD_MAX_LEN);
constexpr std::uint32_t kSshSourceConnectionWindowMs =
    static_cast<std::uint32_t>(CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS);

/* --- Keyring (SPEC-005) ----------------------------------------------------- */
constexpr const char *kKeyringNamespace = CONFIG_APP_NVS_KEYRING_NAMESPACE;
constexpr std::size_t kKeyringMaxKeys = 16; /* REQ-004-04 capacity */

/* --- Fan (SPEC-011) --------------------------------------------------------- */
#ifdef CONFIG_APP_FAN_ENABLE
constexpr bool kFanEnabled = true;
#else
constexpr bool kFanEnabled = false;
#endif
constexpr int kFanPwmGpio = CONFIG_APP_FAN_PWM_GPIO;
constexpr int kFanTachoGpio = CONFIG_APP_FAN_TACHO_GPIO;
constexpr int kFanPwmHz = CONFIG_APP_FAN_PWM_HZ;
constexpr int kFanPwmDutyBits = CONFIG_APP_FAN_PWM_DUTY_BITS;
constexpr int kFanPulsesPerRev = CONFIG_APP_FAN_PULSES_PER_REV;
constexpr std::uint32_t kFanWindowMs = static_cast<std::uint32_t>(CONFIG_APP_FAN_TACHO_WINDOW_MS);
constexpr std::uint32_t kFanTachoPollUs = static_cast<std::uint32_t>(CONFIG_APP_FAN_TACHO_POLL_US);
constexpr const char *kFanDefaultMode = CONFIG_APP_FAN_DEFAULT_MODE; /* "open"/"closed" */
constexpr int kFanDefaultDutyPct = CONFIG_APP_FAN_DEFAULT_DUTY_PCT;
constexpr std::int32_t kFanDefaultSetpointRpm = CONFIG_APP_FAN_DEFAULT_SETPOINT_RPM;
/* Gains are Kconfig integers in thousandths (Kconfig has no float type):
 * 50 = 0.05 %duty/RPM, 20 = 0.02 %duty/(RPM s). Pure PI, no derivative. */
constexpr float kFanKp = static_cast<float>(CONFIG_APP_FAN_KP) / 1000.0f;
constexpr float kFanKi = static_cast<float>(CONFIG_APP_FAN_KI) / 1000.0f;
constexpr int kFanDutyMin = CONFIG_APP_FAN_DUTY_MIN;
constexpr int kFanDutyMax = CONFIG_APP_FAN_DUTY_MAX;
constexpr std::int32_t kFanRpmMin = CONFIG_APP_FAN_RPM_MIN;
constexpr std::int32_t kFanRpmMax = CONFIG_APP_FAN_RPM_MAX;
constexpr std::uint32_t kFanSoftStartMs = static_cast<std::uint32_t>(CONFIG_APP_FAN_SOFTSTART_MS);
constexpr std::int32_t kFanStallRpm = CONFIG_APP_FAN_STALL_RPM;
constexpr std::uint32_t kFanStallTimeMs = static_cast<std::uint32_t>(CONFIG_APP_FAN_STALL_TIME_MS);
constexpr std::uint32_t kFanStallRetryMs = static_cast<std::uint32_t>(CONFIG_APP_FAN_STALL_RETRY_MS);
constexpr const char *kFanNamespace = CONFIG_APP_NVS_FAN_NAMESPACE;

/* --- Post-mortem (SPEC-002) ------------------------------------------------- */
constexpr const char *kPostmortemNamespace = CONFIG_APP_NVS_POSTMORTEM_NAMESPACE;

/* --- RPi control (SPEC-009) ------------------------------------------------ */
constexpr int kRpiPwrGpio = CONFIG_APP_RPI_PWR_GPIO;
constexpr int kRpiBootSelGpio = CONFIG_APP_RPI_BOOT_SEL_GPIO;
constexpr std::uint32_t kPwrHardOffHoldMs = static_cast<std::uint32_t>(CONFIG_APP_PWR_HARD_OFF_HOLD_MS);
constexpr std::uint32_t kPwrOffWaitMs = static_cast<std::uint32_t>(CONFIG_APP_PWR_OFF_WAIT_MS);
constexpr std::uint32_t kPwrHoldMs = static_cast<std::uint32_t>(CONFIG_APP_PWR_HOLD_MS);
constexpr std::uint32_t kPwrSettleMs = static_cast<std::uint32_t>(CONFIG_APP_PWR_SETTLE_MS);
constexpr std::uint32_t kBootSelHoldMs = static_cast<std::uint32_t>(CONFIG_APP_BOOT_SEL_HOLD_MS);

/* --- Serial bridge (SPEC-010) ---------------------------------------------- */
constexpr int kRpiBaud = CONFIG_APP_RPI_BAUD;
constexpr int kRpiRxGpio = CONFIG_APP_RPI_RX_GPIO;
constexpr int kRpiTxGpio = CONFIG_APP_RPI_TX_GPIO;
constexpr std::uint8_t kBridgeEscape = static_cast<std::uint8_t>(CONFIG_APP_BRIDGE_ESCAPE);
#ifdef CONFIG_APP_RPI_HISTORY_ENABLE
constexpr bool kHistoryEnabled = true;
#else
constexpr bool kHistoryEnabled = false;
#endif
constexpr std::size_t kHistoryBytes = static_cast<std::size_t>(CONFIG_APP_RPI_HISTORY_BYTES);
constexpr std::size_t kHistoryMaxLine = static_cast<std::size_t>(CONFIG_APP_RPI_HISTORY_MAX_LINE);
constexpr std::uint32_t kHistoryPollMs = static_cast<std::uint32_t>(CONFIG_APP_RPI_HISTORY_POLL_MS);
constexpr std::size_t kRpiRxBuffer = static_cast<std::size_t>(CONFIG_APP_RPI_RX_BUFFER);
/* Bridge forward ring: mutex-guarded fixed ring, drop-oldest (SPEC-010). */
constexpr std::size_t kBridgeRingBytes = 4096;

/* --- Lifecycle (SPEC-008) -------------------------------------------------- */
constexpr std::uint32_t kMarkValidGraceMs = static_cast<std::uint32_t>(CONFIG_APP_MARK_VALID_GRACE_MS);
#ifdef CONFIG_APP_MARK_VALID_DISABLE
constexpr bool kMarkValidDisable = true;
#else
constexpr bool kMarkValidDisable = false;
#endif
#ifdef CONFIG_APP_QEMU_TEST
constexpr bool kQemuTest = true;
#else
constexpr bool kQemuTest = false;
#endif

} /* namespace config */