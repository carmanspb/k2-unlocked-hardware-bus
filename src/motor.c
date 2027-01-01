// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

/*
 * Independently written operation allowlist derived from K2 Unlocked Klipper
 * 85761ed3d: motor_control.py MotorFirmwareClient, k2_belt_tension.py,
 * external_rfid_reader.py, and motor_map.json. Retain MCU motion and safety
 * policy in Klipper. The shared UART never routes the separate nozzle/E MCU.
 */
#include "motor.h"
#include <string.h>

/* Known MOT2 parameter widths match X/Y/Z/Z1 in the pinned motor-map source.
 * A missing entry is not permission to explore arbitrary register IDs. */
static const uint8_t motor_parameter_width[256] = {
    [0] = 2, [1] = 2, [2] = 2, [3] = 2, [4] = 4, [5] = 4, [6] = 2,
    [7] = 2, [8] = 4, [9] = 4, [10] = 2, [11] = 2, [12] = 2, [13] = 4,
    [14] = 4, [20] = 4, [21] = 4, [23] = 4, [25] = 4, [26] = 4, [28] = 4,
    [30] = 4, [41] = 4, [42] = 4, [43] = 4, [63] = 2, [64] = 2, [66] = 2,
    [67] = 2, [70] = 4, [86] = 4, [87] = 4, [89] = 4, [94] = 2, [95] = 4,
    [97] = 4, [102] = 4, [103] = 4, [105] = 4, [110] = 2, [111] = 4, [113] = 4,
    [116] = 4, [117] = 4, [118] = 4, [119] = 4, [120] = 4, [121] = 4, [122] = 2,
    [123] = 4, [125] = 4, [127] = 4, [128] = 2, [130] = 4, [168] = 2, [173] = 2,
    [179] = 4, [180] = 4, [181] = 4, [182] = 4, [183] = 4, [187] = 4, [188] = 4,
    [189] = 4, [190] = 4, [191] = 4, [192] = 4, [200] = 2, [217] = 2, [218] = 4,
    [220] = 4, [221] = 4, [222] = 4, [223] = 4, [224] = 2, [225] = 2, [227] = 4,
};

static void mutation(struct k2_motor_op *op, enum k2_motor_action action,
                     uint32_t max_ms, bool idle, bool silent)
{
    op->action = action;
    op->mutation = true;
    op->requires_idle = idle;
    op->silent = silent;
    op->safe_retry = false;
    op->max_attempts = 1;
    op->max_response_ms = max_ms;
}

bool k2_motor_describe(const uint8_t *b, size_t n, struct k2_motor_op *out)
{
    if (!b || !out || n < 4 || n > K2_FRAME_MAX - 2
        || b[1] < 3 || n != (size_t)b[1] + 1)
        return false;
    const uint8_t addr = b[0], header = b[2], fn = b[3];
    const uint8_t *p = b + 4;
    const size_t len = n - 4;
    struct k2_motor_op op = {
        .action = MOTOR_READ, .address = addr, .function = fn,
        .request_opcode = len ? p[0] : 0,
        .max_response_ms = 1000, .max_attempts = 1, .safe_retry = true,
    };
    if (addr == 0x11) {
        /* Exact side-reader cached record operation, not a tag writer. */
        if (header != 0xff || fn != 0x02 || len != 0)
            return false;
        op.action = MOTOR_SIDE_CACHE_READ;
        op.max_response_ms = 500;
        op.max_attempts = 2;
    } else if (addr == 0x21 || addr == 0x22) {
        if (header != 0)
            return false;
        op.action = MOTOR_BELT_READ;
        switch (fn) {
        case 0x00: /* READ_VERSION */
        case 0x06: /* READ_ADC */
            if (len != 0) return false;
            break;
        case 0x02: /* READ_FLASH record 3 */
            if (len != 1 || p[0] != 3) return false;
            break;
        case 0x04: /* WRITE_FLASH: record 3 + position/calibration */
            if (len != 13 || p[0] != 3) return false;
            mutation(&op, MOTOR_BELT_WRITE, 1000, true, false);
            break;
        case 0x08: /* MOVE_SLIDER */
            if (len != 5) return false;
            mutation(&op, MOTOR_BELT_WRITE, 1000, true, false);
            break;
        default:
            return false;
        }
    } else if (addr == 0xff) {
        /* The only motor broadcast in the shared-bus client. Klipper must
         * authorize this against verified current address-strap evidence. */
        if (header != 0 || fn != 0x0e || len != 1 || p[0] != 1)
            return false;
        mutation(&op, MOTOR_WAKE, 50, true, true);
        op.priority_allowed = true;
    } else {
        if (addr < 0x81 || addr > 0x84 || header != 0 || len < 1)
            return false;
        switch (fn) {
        case 0x0e: /* known-address query, after wake */
            if (len != 1 || p[0] != 2) return false;
            op.action = MOTOR_STARTUP_PROBE;
            op.priority_allowed = true;
            break;
        case 0x0c: /* protection query / clear */
            if (len != 1) return false;
            if (p[0] == 11) {
                op.action = MOTOR_PROTECTION;
                op.priority_allowed = true;
            } else if (p[0] == 5) {
                mutation(&op, MOTOR_SAFETY_CONTROL, 50, false, true);
                op.priority_allowed = true;
            } else {
                return false;
            }
            break;
        case 0x05: /* control disable / query */
            if (len != 1) return false;
            if (p[0] == 1) {
                mutation(&op, MOTOR_SAFETY_CONTROL, 50, false, true);
            } else if (p[0] == 4) {
                op.action = MOTOR_PROTECTION;
            } else {
                return false;
            }
            break;
        case 0x11: /* stall mode (raw X calibration modes, XY homing) */
            if (len != 1) return false;
            if (p[0] != 4)
                mutation(&op, MOTOR_SAFETY_CONTROL, 1000, false, false);
            break;
        case 0x08: /* GET MCU temperature index */
            if (len != 1 || p[0] != 17) return false;
            break;
        case 0x06: /* system parameter */
        case 0x07: { /* flash parameter */
            bool flash = fn == 0x07;
            uint8_t read_op = flash ? 6 : 2;
            uint8_t write_op = flash ? 5 : 1;
            if (p[0] == read_op) {
                if (len != 2 || !motor_parameter_width[p[1]]) return false;
                op.param_width = motor_parameter_width[p[1]];
            } else if (p[0] == write_op) {
                if (len < 2 || !motor_parameter_width[p[1]]
                    || len != 2u + motor_parameter_width[p[1]])
                    return false;
                op.param_width = motor_parameter_width[p[1]];
                mutation(&op, MOTOR_SERVICE_WRITE, flash ? 8000 : 1000,
                         true, false);
            } else if (p[0] == 3 && len == 1) {
                mutation(&op, MOTOR_SERVICE_WRITE, flash ? 8000 : 1000,
                         true, false);
            } else {
                return false;
            }
            break;
        }
        case 0x03: /* encoder calibration starts one operation */
        case 0x04: /* electrical-offset calibration */
            if (len != 1 || p[0] != 0) return false;
            mutation(&op, MOTOR_SERVICE_WRITE, 60000, true, false);
            break;
        default:
            return false;
        }
    }
    *out = op;
    return true;
}

bool k2_motor_request(const struct k2_motor_op *op, const uint8_t *b,
                      size_t n, struct k2_frame *out)
{
    struct k2_motor_op actual;
    /* Recheck operation identity and all classification-relevant properties.
     * A caller cannot modify a descriptor to change permission/timeout. */
    if (!op || !out || !k2_motor_describe(b, n, &actual)
        || actual.address != op->address || actual.function != op->function
        || actual.action != op->action
        || actual.request_opcode != op->request_opcode
        || actual.param_width != op->param_width
        || actual.mutation != op->mutation
        || actual.requires_idle != op->requires_idle
        || actual.priority_allowed != op->priority_allowed
        || actual.silent != op->silent || actual.safe_retry != op->safe_retry
        || actual.max_response_ms != op->max_response_ms
        || actual.max_attempts != op->max_attempts)
        return false;
    return k2_build_frame(b[0], b[2], b[3], b + 4, n - 4, out);
}

static bool ascii_nonempty(const uint8_t *data, size_t len)
{
    bool nonempty = false;
    for (size_t i = 0; i < len; ++i) {
        if (data[i] > 0x7f) return false;
        if (data[i] && data[i] != ' ') nonempty = true;
    }
    return nonempty;
}

enum k2_motor_reply_result k2_motor_classify_reply(
    const struct k2_motor_op *op, const struct k2_frame *f)
{
    if (!op || !f || !k2_frame_valid(f) || f->bytes[4] != op->function)
        return MOTOR_REPLY_UNRELATED;
    if (op->address == 0xff) {
        // Unexpected genuine wake response is preserved for the existing
        // consumer. It is never fabricated as a successful ACK.
        return f->bytes[1] >= 0x81 && f->bytes[1] <= 0x84 ?
               MOTOR_REPLY_MATCHED : MOTOR_REPLY_UNRELATED;
    }
    if (f->bytes[1] != op->address) return MOTOR_REPLY_UNRELATED;
    if (op->silent) return MOTOR_REPLY_MATCHED;
    const uint8_t status = f->bytes[3];
    const uint8_t *p = f->bytes + 5;
    const size_t n = (size_t)f->len - 6;
    bool valid = true;
    if (op->action == MOTOR_SIDE_CACHE_READ) {
        // Explicit reader error status reaches the existing application
        // guard; no successful record shape is asserted for that error.
        valid = status != 0 || (n == 7 && !memcmp(p,"unknown",7)) ||
                (n == 40 && ascii_nonempty(p,n));
    } else if (op->action == MOTOR_BELT_READ || op->action == MOTOR_BELT_WRITE) {
        size_t expected = op->function == 2 || op->function == 4 ? 13 :
                          op->function == 8 ? 5 : 4;
        valid = status == 0 && n == expected;
    } else {
        switch (op->function) {
        case 0x0e:
            // Pinned startup probe decodes status only; older responses can
            // omit a payload. A reported address must agree with the source.
            valid = !(status & ~0x07u) &&
                    (n == 0 || (n == 1 && p[0] == op->address));
            break;
        case 0x0c: {
            valid = n == 8 && !(status & ~0x07u);
            if (valid) {
                bool fault = p[0] || p[1] || p[2] || p[3];
                bool warning = p[4] || p[5] || p[6] || p[7];
                valid = fault == ((status & 2) != 0) &&
                        warning == ((status & 4) != 0);
            }
            break;
        }
        case 0x05: valid = n >= 3; break;
        case 0x08: valid = n == 4; break;
        case 0x11:
            valid = n >= 1 && (op->request_opcode == 4 ||
                              p[0] == op->request_opcode);
            break;
        case 0x06: case 0x07:
            // The original parser accepts an empty result, a single-byte
            // write ACK, or a register-sized read/value response.
            if (op->param_width)
                valid = n == 0 || n == op->param_width ||
                        (op->mutation && n == 1);
            break;
        case 0x03: case 0x04:
            // Calibration firmware responses have optional result fields.
            // Do not assume an unverified firmware-specific response width.
            break;
        default: break;
        }
    }
    return valid ? MOTOR_REPLY_MATCHED : MOTOR_REPLY_INVALID;
}

bool k2_motor_reply_matches(const struct k2_motor_op *op,
                             const struct k2_frame *f)
{
    return k2_motor_classify_reply(op,f) == MOTOR_REPLY_MATCHED;
}

bool k2_motor_recovery_healthy(const struct k2_motor_op *op,
                               const struct k2_frame *f)
{
    if (!op || op->mutation || op->silent ||
        !k2_motor_reply_matches(op, f) || f->bytes[3] != 0)
        return false;
    if (op->action == MOTOR_SIDE_CACHE_READ)
        return op->address == 0x11 && op->function == 2;
    if (op->action != MOTOR_PROTECTION || op->address < 0x81 ||
        op->address > 0x84 || op->function != 0x0c ||
        op->request_opcode != 11 || f->len != 14)
        return false;
    for (size_t i = 5; i < 13; ++i)
        if (f->bytes[i]) return false;
    return true;
}

bool k2_motor_recovery_event(const struct k2_frame *f)
{
    /* A suspicious protection event is not benign merely because the
     * status and mask are inconsistent. Preserve the original boundary. */
    if (!f || !k2_frame_valid(f) || f->bytes[1] < 0x81 ||
        f->bytes[1] > 0x84 || f->bytes[4] != 0x0c)
        return false;
    if (f->bytes[3] != 0) return true;
    if (f->len == 14)
        for (size_t i = 5; i < 13; ++i)
            if (f->bytes[i]) return true;
    return false;
}

bool k2_motor_qualified_chatter(const struct k2_frame *f)
{
    /* The only trailing chatter signature qualified in the historical
     * modeled Y-belt reproduction; no broader physical device claim. */
    return f && k2_frame_valid(f) && f->len == 7 &&
           f->bytes[1] == 0x22 && f->bytes[3] == 0 &&
           f->bytes[4] == 0 && f->bytes[5] == 1;
}

enum k2_readiness k2_motor_driver_readiness(const struct k2_motor_op *op,
                                            const struct k2_frame *f)
{
    if(op->action!=MOTOR_PROTECTION || op->address<0x81 || op->address>0x82 ||
       op->function!=5 || op->request_opcode!=4 || f->len!=9 ||
       f->bytes[3]!=0 || k2_motor_classify_reply(op,f)!=MOTOR_REPLY_MATCHED)
        return READINESS_INVALID;
    const uint8_t *p=f->bytes+5;
    if(p[0]>1 || p[1]>1 || p[2]>1) return READINESS_INVALID;
    return !p[0] && p[1] && p[2]?READINESS_READY:READINESS_PENDING;
}
