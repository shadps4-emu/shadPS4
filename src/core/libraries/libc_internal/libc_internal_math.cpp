// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include "common/assert.h"
#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::LibcInternal {

double PS4_SYSV_ABI internal_sin(double x) {
    return std::sin(x);
}

float PS4_SYSV_ABI internal_sinf(float x) {
    return sinf(x);
}

double PS4_SYSV_ABI internal_cos(double x) {
    return std::cos(x);
}

float PS4_SYSV_ABI internal_cosf(float x) {
    return cosf(x);
}

void PS4_SYSV_ABI internal_sincos(double x, double* sinp, double* cosp) {
    *sinp = std::sin(x);
    *cosp = std::cos(x);
}

void PS4_SYSV_ABI internal_sincosf(float x, float* sinp, float* cosp) {
    *sinp = sinf(x);
    *cosp = cosf(x);
}

double PS4_SYSV_ABI internal_tan(double x) {
    return std::tan(x);
}

float PS4_SYSV_ABI internal_tanf(float x) {
    return tanf(x);
}

double PS4_SYSV_ABI internal_asin(double x) {
    return std::asin(x);
}

float PS4_SYSV_ABI internal_asinf(float x) {
    return asinf(x);
}

double PS4_SYSV_ABI internal_acos(double x) {
    return std::acos(x);
}

float PS4_SYSV_ABI internal_acosf(float x) {
    return acosf(x);
}

double PS4_SYSV_ABI internal_atan(double x) {
    return std::atan(x);
}

float PS4_SYSV_ABI internal_atanf(float x) {
    return atanf(x);
}

double PS4_SYSV_ABI internal_atan2(double y, double x) {
    return std::atan2(y, x);
}

float PS4_SYSV_ABI internal_atan2f(float y, float x) {
    return atan2f(y, x);
}

double PS4_SYSV_ABI internal_exp(double x) {
    return std::exp(x);
}

float PS4_SYSV_ABI internal_expf(float x) {
    return expf(x);
}

double PS4_SYSV_ABI internal_exp2(double x) {
    return std::exp2(x);
}

float PS4_SYSV_ABI internal_exp2f(float x) {
    return std::exp2f(x);
}

double PS4_SYSV_ABI internal_pow(double x, double y) {
    return std::pow(x, y);
}

float PS4_SYSV_ABI internal_powf(float x, float y) {
    return powf(x, y);
}

double PS4_SYSV_ABI internal_log(double x) {
    return std::log(x);
}

float PS4_SYSV_ABI internal_logf(float x) {
    return logf(x);
}

double PS4_SYSV_ABI internal_log10(double x) {
    return std::log10(x);
}

float PS4_SYSV_ABI internal_log10f(float x) {
    return log10f(x);
}

void RegisterlibSceLibcInternalMath(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceLibcInternal", 1, "libSceLibcInternal");
    lib.Export<&internal_sin>("H8ya2H00jbI");
    lib.Export<&internal_sinf>("Q4rRL34CEeE");
    lib.Export<&internal_cos>("2WE3BTYVwKM");
    lib.Export<&internal_cosf>("-P6FNMzk2Kc");
    lib.Export<&internal_sincos>("jMB7EFyu30Y");
    lib.Export<&internal_sincosf>("pztV4AF18iI");
    lib.Export<&internal_tan>("T7uyNqP7vQA");
    lib.Export<&internal_tanf>("ZE6RNL+eLbk");
    lib.Export<&internal_asin>("7Ly52zaL44Q");
    lib.Export<&internal_asinf>("GZWjF-YIFFk");
    lib.Export<&internal_acos>("JBcgYuW8lPU");
    lib.Export<&internal_acosf>("QI-x0SL8jhw");
    lib.Export<&internal_atan>("OXmauLdQ8kY");
    lib.Export<&internal_atanf>("weDug8QD-lE");
    lib.Export<&internal_atan2>("HUbZmOnT-Dg");
    lib.Export<&internal_atan2f>("EH-x713A99c");
    lib.Export<&internal_exp>("NVadfnzQhHQ");
    lib.Export<&internal_expf>("8zsu04XNsZ4");
    lib.Export<&internal_exp2>("dnaeGXbjP6E");
    lib.Export<&internal_exp2f>("wuAQt-j+p4o");
    lib.Export<&internal_pow>("9LCjpWyQ5Zc");
    lib.Export<&internal_powf>("1D0H2KNjshE");
    lib.Export<&internal_log>("rtV7-jWC6Yg");
    lib.Export<&internal_logf>("RQXLbdT2lc4");
    lib.Export<&internal_log10>("WuMbPBKN1TU");
    lib.Export<&internal_log10f>("lhpd6Wk6ccs");
}

} // namespace Libraries::LibcInternal
