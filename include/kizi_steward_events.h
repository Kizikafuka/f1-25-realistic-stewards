/* SPDX-License-Identifier: MIT
 * Realistic Stewards (kizi.steward): the events it fires for other add-ons, e.g. a broadcast overlay.
 *
 * Both are add-on events defined under the add-on's id (swofty::events::define, then fire), so a subscriber needs no
 * header from us beyond this one and works whether or not kizi.steward is installed (the points just never fire).
 * Subscribe by name, e.g. swofty::events::on("kizi.steward.decision").after(...): the payload starts with its size.
 *
 * Flow for one incident:
 *   1. kizi.steward.investigation   a few seconds after the contact (we watch what it did for 8 s first), or when a
 *                                   track limits strike / an off-track overtake needs a decision.
 *   2. kizi.steward.decision        after the user's decision time (at once / 20 s / 60 s; default 20 s), with the same
 *                                   id. outcome 0 = no further action. Fired BEFORE the game penalty is issued, so the
 *                                   game's own Penalty event (race control) follows it for a time penalty or warning.
 * Pure racing incidents never open an investigation. When the game had already reached its own decision on the same
 * collision (it warns AI cars for small collisions), that decision is held and either replaced by ours (investigation
 * and decision then fire back to back, no delay) or passed on unchanged (then no kizi.steward events for it).
 *
 * Car numbers are the game's vehicle index: the same as race control's Penalty event, the live state and UDP car index.
 * All fields are plain C types; later versions only add fields at the end (check size / version).
 */
#ifndef KIZI_STEWARD_EVENTS_H
#define KIZI_STEWARD_EVENTS_H

#include <stdint.h>

#define KIZI_STEWARD_EVENT_INVESTIGATION "kizi.steward.investigation"
#define KIZI_STEWARD_EVENT_DECISION "kizi.steward.decision"
#define KIZI_STEWARD_EVENTS_VERSION 1u

#define KIZI_STEWARD_NO_CAR 255u

/* investigation kind */
#define KIZI_STEWARD_KIND_COLLISION 1u      /* causing a collision */
#define KIZI_STEWARD_KIND_TRACK_LIMITS 2u   /* exceeding track limits (strikes) */
#define KIZI_STEWARD_KIND_OFF_TRACK 3u      /* leaving the track and gaining a lasting advantage */

/* decision outcome */
#define KIZI_STEWARD_OUTCOME_NO_ACTION 0u   /* no further action */
#define KIZI_STEWARD_OUTCOME_TIME 1u        /* time penalty, seconds in the payload */
#define KIZI_STEWARD_OUTCOME_WARNING 2u     /* warning (the black and white flag for track limits) */

typedef struct KiziStewardInvestigation {
    uint32_t size;      /* sizeof(KiziStewardInvestigation) as fired */
    uint32_t version;   /* KIZI_STEWARD_EVENTS_VERSION */
    uint32_t id;        /* investigation id, from 1, unique within the session; the decision repeats it */
    uint8_t car_a;      /* the car under investigation */
    uint8_t car_b;      /* the other car involved, KIZI_STEWARD_NO_CAR when none (track limits) */
    uint8_t kind;       /* KIZI_STEWARD_KIND_* */
    uint8_t reserved;
    int32_t lap;        /* lap of the incident, from 1 (race control's numbering) */
} KiziStewardInvestigation;

typedef struct KiziStewardDecision {
    uint32_t size;          /* sizeof(KiziStewardDecision) as fired */
    uint32_t version;       /* KIZI_STEWARD_EVENTS_VERSION */
    uint32_t id;            /* the investigation's id */
    uint8_t car;            /* the car the decision is about (car_a of the investigation) */
    uint8_t other;          /* the other car, KIZI_STEWARD_NO_CAR when none */
    uint8_t outcome;        /* KIZI_STEWARD_OUTCOME_* */
    uint8_t infringement;   /* the game's / UDP infringement type: 3 big collision, 4 small collision,
                               7 corner cutting gained time, 8 corner cutting overtake (0 with no action) */
    uint32_t seconds;       /* time penalty seconds, 0 otherwise */
    int32_t lap;            /* lap of the incident, from 1 */
} KiziStewardDecision;

#endif
