#pragma once

void Install_KeypressTimelineDisable();

// Swallows Ctrl+Z in SFM while dragging on the upper timestrip (SFM's main thread only)
void Uninstall_CtrlZSuppression();

// mouse hooks + keyboard hook only in place while Opt::graphEditorStability is on
void RefreshGraphEditorStabilityHooks();
