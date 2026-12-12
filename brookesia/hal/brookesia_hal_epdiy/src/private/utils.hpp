/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "sdkconfig.h"
#if !CONFIG_BROOKESIA_HAL_EPDIY_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif
#undef BROOKESIA_LOG_TAG
#define BROOKESIA_LOG_TAG "HalEpdiy"
#include "brookesia/lib_utils/check.hpp"
#include "brookesia/lib_utils/log.hpp"
