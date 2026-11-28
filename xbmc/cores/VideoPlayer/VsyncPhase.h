/*
 *  Copyright (C) 2026 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

class CDVDClock;

// The clock sync phase s (vsync adjust -s) of the vsync presenter. It is none after
// CDVDClock::SetVsyncAdjust(), pending a reading, or published at the clock epoch it was read at.
// The epoch changes with the clock mapping. Every method runs under the clock's lock.
class CVsyncPhase
{
public:
  explicit CVsyncPhase(CDVDClock& clock) : m_clock(clock) {}
  CVsyncPhase(const CVsyncPhase&) = delete;
  CVsyncPhase& operator=(const CVsyncPhase&) = delete;

  //! The display vsync period the clock sync holds the clock to, 0 when off or without the
  //! vsync presenter. The display period stays, no longer held to whole periods.
  void SetPhasePeriod(double period);
  //! The phase period, 0 when off or without the vsync presenter, and the period of the
  //! pictures on the display, a refresh without a picture. With `whole` the clock sync holds the
  //! clock to it, so a clock move keeps the picture only by whole periods.
  void SetPeriods(double phasePeriod, double displayPeriod, bool whole);
  //! Ends the phase and waits for a phase reading; a vsync adjust set without a phase is cleared
  void SetVsyncPhasePending();
  //! Ends a pending or published phase, which moves into the clock, so the clock with the
  //! vsync adjust stays; a vsync adjust set without a phase stays
  void EndVsyncPhase();
  //! Takes `step`, a phase reading with the clock of `epoch`: the clock with the vsync adjust, plus
  //! the display latency, minus the pts of the picture on screen, DVD_NOPTS_VALUE for none.
  //! Returns the phase that holds: a running mean of the readings since the last restart,
  //! the newest weighted at least as one of the 31 in the render manager's clock sync average.
  //! The first of them is a shift the audio follows.
  //! A phase not read at the current epoch ends when no reading can come, so not while a vsync
  //! has a `picture` to read; an ended one starts again from a reading only with `restart`. At a
  //! whole phase period off, the clock and the phase move by it together.
  double ApplyVsyncPhaseReading(double step, int epoch, bool restart, bool picture);
  //! Moves a published phase by a change `delay` of the video delay: the video by whole phase
  //! periods, the clock the audio follows by the rest. No move without a published phase, a phase
  //! period or at a speed adjust.
  void ShiftVsyncPhase(double delay);
  //! 0 without a phase, -1 while pending or published at an older epoch, else an id that
  //! changes at a new epoch, after pending or none, and at a phase shift
  int GetVsyncPhaseId();
  //! As GetVsyncPhaseId(), with `shift` the sum of all phase shifts, marked as followed,
  //! and the phase period, 0 without a phase or while the speed is adjusted
  int FollowVsyncPhase(double& shift, double& period);
  //! The display period and `whole` as set, without following the shift; false before a display
  //! period is set and while the phase is pending or published at an older epoch
  bool GetDisplayPeriod(double& period, bool& whole);
  //! Asks the audio to book the phase shifts it has not followed, if a delay change made one
  void CommitVsyncShift();
  //! Whether a commit asked for since the audio last followed is still owed, once
  bool TakeVsyncShiftCommit();

private:
  friend class CDVDClock;

  enum class State
  {
    NONE,
    PENDING,
    PUBLISHED,
  };

  void SetVsyncPhase(double vsyncPhase);
  // a new clock mapping: the phase read on the old one is dropped and waits for a reading
  void DropVsyncPhase();
  // moves `phase` of the phase into the clock, so the clock with the vsync adjust stays
  void FoldPhase(double phase);

  // the readings in one average of the render manager's clock sync
  static constexpr int PHASE_READINGS = 31;

  CDVDClock& m_clock;
  double m_phasePeriod{0.0};
  double m_displayPeriod{0.0};
  bool m_wholeDisplayPeriods{false};
  State m_state{State::NONE};
  int m_epoch{0};
  int m_generation{0};
  int m_readings{0};
  // the sum of all phase shifts, and its value when the audio last followed it
  double m_shift{0.0};
  double m_shiftFollowed{0.0};
  bool m_delayShifted{false};
  bool m_shiftCommit{false};
};
