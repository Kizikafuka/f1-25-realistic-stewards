# Realistic Stewards (kizi.steward)

F1 25's stewards only give AI cars warnings for collisions, never time penalties. This addon judges every contact the
game reports in a race like real stewards would, and gives the car at fault the game's own time penalty. So the penalty
shows in the game's penalty popup, timing, results and race control, and in Swofty's F1 Broadcast Overlay.

**Experimental.** Contact penalties are tested in races at Baku, Austria and Bahrain.

## How a contact is judged

1. **Only real contacts.** A contact counts when the game itself reports a collision. The same two cars are judged at
   most once every 8 s, because the game reports a side-by-side battle every few seconds.
2. **Who caused it**, from where the two cars were and how they moved just before the contact:
   - **One car behind the other:** the car behind is to blame only for a real hit, a closing speed of at least 12 km/h
     (Realistic). A slower nudge only counts as having contributed. If the car in front slowed into the other, it's a
     racing incident.
   - **Side by side:** the car that moved across the track into the other. Sideways speed is measured against the
     track's direction, which the addon learns from the field as the cars drive. Both cars must have been closing on
     each other.
   - **Anything else:** a racing incident.
3. **What it cost the other car**, watched for a few seconds after the contact:
   - speed lost compared with the car at fault (in a braking zone both slow down, so only the extra loss counts);
   - places lost to other cars (the place taken by the car at fault is just the pass);
   - a puncture, or retiring from the damage. A car that retires with a mechanical failure (for example a Canned
     Events failure) was not put out by the contact, so that never counts against anyone.

   If the other car goes into the pits, what happens from its pit entry on (the pit limiter, the places its stop
   costs, turning into the pit lane) is not counted. A hard closing speed on a car slowing for the pit entry is not a
   consequence by itself either.
4. **Decision**, following the F1 guidelines (a penalty only when a driver is wholly or mainly to blame):

   | | big consequence | small consequence | none |
   | --- | --- | --- | --- |
   | wholly to blame | 10 s | 5 s | no further action |
   | contributed | 5 s (not on Lenient) | no further action | no further action |
   | racing incident | no further action | no further action | no further action |

   Small: 25%+ more speed lost, a place lost to others, knocked 25+ degrees off line (15+ with some speed lost), or a
   rear hit at twice the closing speed above. A side touch that cost nothing gets no further action. Big: retired from
   the damage, a puncture, 50%+ more speed lost, or 3+ places lost to others. Lap 1 counts one step
   less (option). One penalty per car per 10 s.

| Strictness | rear hit from | moving across | small / big speed loss | big = places lost |
| --- | --- | --- | --- | --- |
| Lenient | 18 km/h | 2.5 m/s | 35% / 60% | 4 |
| Realistic | 12 km/h | 1.8 m/s | 25% / 50% | 3 |
| Strict | 8 km/h | 1.2 m/s | 15% / 40% | 2 |

Nothing is judged under the safety car, the VSC or a red flag, in the pits, or after the chequered flag.

When the addon decides an incident, the game's own warning for the same contact is replaced, so there is one decision
per incident. If the addon finds one car at fault, the game's warning for the other car is dropped.

## Flashbacks

The game rewinds its own state on a flashback, and since 0.6.2 the stewards follow it. Once the race runs again after
the flashback screen:

- a contact that happened after the point you went back to is forgotten, and its pending decision is dropped;
- a penalty for a contact that still happened (before that point), which the game took away because it was given after
  that point, is given again.

While the flashback screen is open, nothing is judged or decided.

## Decision time

The decision comes after the decision time: 20 s by default (Realistic), at once, or 60 s. Until then the incident is
under investigation.

**F1 Broadcast Overlay:** the overlay shows the penalty in its race control and tower. Its incident card does not know
this addon's decisions yet, so it can keep showing UNDER INVESTIGATION after a penalty. That changes once the overlay's
steward cards are out. Turn off its "Investigations" option if the cards bother you.

## Track limits (experimental, off by default)

The addon can count a strike each time the game deletes a car's lap: final warning at the 3rd strike (Strict 2nd,
Lenient 4th), then 5 s for each one after. It can also give 5 s for a place taken off track and not given back within
10 s. **The game does not delete AI laps or judge their corner cuts**, so these only catch cars the game already judges.
That's why both are off. Our own off-track detection for AI cars may come later.

## Race report

Every contact and decision, with its numbers, is written once when the race ends to the addon's own storage:
`SwoftyMod\addon-storage\kizi.steward\race_<date>_<time>.txt` (a tab-separated table; the newest 20 are kept). Send
that file with a bug report. The game log only gets the decisions, so it costs no FPS while racing.

## Options

Penalties (give / log only), Who is judged (AI cars / everyone), Strictness, Decision time, Lap 1 leniency, Track
limits strikes, Lasting advantage; hidden: every contact in the game log. There is no on/off option: turn the addon
off in the launcher.

## Compatibility

- It uses only launcher bindings, with no custom hooks. These are wrapped: `Sess_RuleManager_Initialise`,
  `Sess_Issue_TimePenalty`, `Sess_Issue_Warning`, `Sess_Issue_DriveThrough` and `Sess_Invalidate_Lap_Thunk`. The game's
  code runs as usual, except its own decision on an incident the addon decides.
- It reads the core's live state and telemetry events and opens no UDP port.
- It fires the add-on events `kizi.steward.investigation` and `kizi.steward.decision` (header
  `include/kizi_steward_events.h`) for overlays.
- Works next to Spectator HUD, League Export, AI Realism, Contact Physics, Canned Events and F1 Broadcast Overlay.

## Not done yet

Off-track detection for AI cars, forcing a car off the track, unsafe rejoins, decisions after the race, penalty points.
