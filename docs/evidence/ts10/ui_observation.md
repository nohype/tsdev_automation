# TS10 evidence: TSDev UI automation

- TSDev v10 drives fine via UIA (computer tool): File > New > Indicator
  created, edited, saved and verified (`0 error(s), 0 warning(s)`;
  status bar SAVED / VERIFIED).
- Saving produced `WorkArea\Bin\elmodule_2_24.ell/.xml` -- Indicator =
  expanded whType 2, naming unchanged.
- The Open dialog (File > Open) shows a "Select Study Type" combo with
  All plus the eight component types: All, ActivityBar, Function,
  Indicator, PaintBar, ProbabilityMap, ShowMe, Strategy, TradingApp --
  same type set.
- Right-click on an item in the Open dialog offers Open / Remove /
  Rename. Remove on a still-open document shows popup
  "The file 'X' is currently open and cannot be removed." -- close the
  document first (File > Close), then Remove works with a
  "Confirm file removal" Yes/Yes-to-all/No/Cancel prompt.
- After Remove, the warehouse record is gone but `elmodule_*.ell/.xml`
  remain on disk (orphan; v10 removes the record only).
- UIA accessibility was flaky while the modal Open dialog was up
  (inspect blocked); pixel-driven automation worked fine.
