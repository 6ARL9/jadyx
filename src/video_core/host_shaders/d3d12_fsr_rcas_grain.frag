// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// RCAS into the 8 bits of the screen from a picture that holds more (boot.cfg "picture_smooth=1").

#version 460 core
#extension GL_GOOGLE_include_directive : enable

#define USE_RCAS 1
#define FSR_GRAIN 1

#include "fidelityfx_fsr.frag"
