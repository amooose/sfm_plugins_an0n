#include <windows.h>
#include <string>
#include "plugin.h"
#include "pythonBridge.h"
#include "safetyhook.hpp"
#include "hookLifetime.h"
#include "optifilmMenu.h"

// ------------------ Handle the Optifilm menu (Settings, Change Log) ------------------
// uses SFM's own python + PySide, timer keeps trying every 500ms until the menu bar exists
// Settings edits optifilm.cfg and applies it live (Optifilm_ApplyConfig), change log reads optifilm_resources/changelog.txt
// (new)/(updated) markers come back whenever changelog.txt changes

static const char* kScript = R"PY(
import os

def _of_main():
    try:
        from PySide import QtGui
    except ImportError:
        os.environ['OPTIFILM_MENU'] = 'nopyside'
        return

    CFG = r'%CFG%'
    VERSION = '%VER%'
    DLL = r'%DLL%'

    # (key, label, description), keys not listed still show up by name at the end
    # ('#', name, '') starts a category: a header with a line under it
    OPTIONS = [
        ('#', 'Viewport and frame rate', ''),
        ('deferScreenFlush', 'Smoother frames (screen copy deferral)',
         "Holds Qt's screen copies until the GPU has caught up, so CPU and GPU work in parallel and a busy GPU can't stall the UI. "
         "Can possibly cause the viewport to feel smoother."),
        ('uiPlaybackCap', 'Cap UI redraws during playback',
         "While playing back, the panels around the viewport (timeline, graph editor) are re-drawn way more than necessary. "
         "Limit the refreshes per second of these. (The viewport itself still runs at full speed. Needs Smoother frames on.)"),
        ('uiPlaybackCapHz', 'UI redraws per second', ''),
        ('elementViewerCap', 'Cap Element Viewer redraws during playback',
         "The Element Viewer redraws every value row on every frame while playing, in some cases it can cause a lot of frame loss. "
         "If you have the Element Viewer open during playback, it now redraws at most this many times a second."),
        ('elementViewerCapHz', 'Element Viewer redraws per second', ''),
        ('controlSliderCap', 'Cap animation set editor slider redraws during playback',
         "Every control slider redraws whenever its value changes, with a lot of controls showing that's over a thousand "
         "redraws a second while playing. They now redraw at most this many times a second during playback."),
        ('controlSliderCapHz', 'Slider redraws per second', ''),
        ('lockColumnRepaintFix', 'Animation set editor lock column repaint fix',
         "With a rig expanded in the animation set editor, the lock column of every animated control gets redrawn on every frame "
         "while playing, even though no lock changed. It now only redraws a lock when its state actually changes."),
        ('viewportPaintDedupe', 'Skip duplicate viewport paints (~+5fps)',
         "Drops extra viewport repaints that would only show the same rendered frame again."),
        ('editorRepaintFix', 'Viewport repaint fix',
         "Stops the whole viewport editor from repainting every frame just to refresh the camera button."),
        ('skipHiddenPresent', 'Skip presents to the hidden engine window',
         "The viewport you see is presented by SFM's own paint. The engine also presents every frame to a window SFM keeps hidden. "
         "This skips those, so the GPU and Windows only handle the frame you actually see."),
        ('keepWindowDC', 'Fewer window manager calls (experimental)',
         "Reuses one drawing context per window when copying the UI to the screen, instead of asking Windows for a new one every time. "
         "Makes SFM less affected by other open apps. Turn off if panels ever draw in the wrong place."),
        ('#', 'System and background apps', ''),
        ('timerResolution1ms', 'Consistent frame pacing (1ms timers)',
         "Asks Windows for 1ms timer precision, so SFM paces the same no matter which other apps are open."),
        ('sfmPriority', 'SFM.exe high priority',
         "Gives SFM priority on the GPU and CPU, and stops Windows from slowing it down when it isn't the focused window. "
         "Helps when browsers, Steam or other animated windows are open on another monitor."),
        ('unfocusedFullSpeed', "Full speed when SFM isn't focused",
         "SFM's engine waits up to 50ms every frame for input while it thinks SFM is in the background. "
         "This removes that wait, so playback keeps its speed when you click another window."),
        ('cacheDisplayQueries', 'Cache display queries',
         "Remembers the screen DPI and display mode for a second instead of asking Windows every frame. "
         "Fewer calls that other open apps can slow down."),
        ('#', 'Rigs and motion paths', ''),
        ('reduceFKLag', 'Smooth FK posing on IK rigs',
         "Moving a control rebuilds its whole motion path on every mouse move, that is what makes FK posing on IK rigs lag. "
         "This makes each rebuild a lot faster, the path looks and updates the same as before."),
        ('attrNameCache', 'Faster attribute lookups (~+5fps)',
         "Remembers the internal id for attribute names SFM looks up every frame (position, transform) instead of re-hashing the name each time."),
        ('fastExprParse', 'Faster rig expressions (~+15fps)',
         "Speeds up the keyword checks SFM does while re-reading rig expression and flex rule formulas every frame."),
        ('batchMotionPath', 'Fast motion path drawing',
         "Draws the viewport motion path (the green dots) in a few batched draw calls instead of thousands."),
        ('pathPulseLimit', 'Motion path pulse cap',
         "Limits the motion path highlight animation to the rate below instead of repainting the viewport nonstop."),
        ('pathPulseHz', 'Pulse repaints per second', ''),
        ('#', 'Ambient occlusion', ''),
        ('aoHalfRes', 'Fast preview AO (temporal) (~+5-10fps)',
         "Computes ambient occlusion at a lower resolution (see AO resolution below) and scales it up before SFM blurs it. The AO noise is averaged over "
         "the last few frames (following the camera), so it's smooth without a static grain or shimmer. "
         "Much faster than SFM's AO, meant for previewing, exports always use SFM's own AO."),
        ('aoTemporalPercent', 'Temporal blend % (higher = less trailing on moving characters, more grain)',
         'Decimals allowed, 0.5 to 100. Usually do 0.5-3.0'),
        ('aoHalfResRaw', 'Fast preview AO (raw)',
         "Same speed-up without the extra smoothing: sharper, but the AO noise stays put while things move."),
        ('aoResolution', 'Fast preview AO resolution',
         "Auto uses half resolution when SFM renders at 1440p or more and full resolution below that, where half looks too coarse. "
         "Full resolution keeps SFM's AO quality and only adds the temporal smoothing (no speed-up)."),
        ('#', 'Volumetric lights', ''),
        ('volumetricCutFix', 'No volumetric flash on shot cuts',
         "SFM keeps the previous shot's light alive for a few frames after a cut and still draws its volumetric, "
         "so the first frame of the next shot comes out brighter in playback and exports. This only draws volumetrics of lights SFM is using this frame."),
        ('volumetricSinglePass', 'Volumetric lights in one pass',
         "SFM draws every volumetric light as 64 slices blended into the image one by one, the main cost of exports with volumetrics. "
         "This draws each light in one pass with the same planes, textures and math. Viewport and exports."),
        ('volumetricFast', 'Faster volumetric lights (experimental)',
         "Viewport only. Renders the light at half resolution with fewer slices per motion blur sample."
         "This does make the final export not exactly the same as SFM's (its very close though at high motion samples). Needs the option above. "
         "This does NOT change your final render export. Exports have their own checkbox for this in the export movie window."),
        ('#', 'Graph editor and timeline', ''),
        ('smartKeyDrag', 'Faster graph editor key drag',
         "While you drag keys, only the newest mouse position is applied.\n"
         "This reduces the laggy feel when dragging/manipulating keys in the graph editor."),
        ('smartKeyDrag_minMs', 'Minimum ms between drag updates', ''),
        ('timelineFPSBoost', 'Faster timeline drawing (~+10fps or more)',
         "Skips the costly timeline number centering (numbers become right-aligned) and stops lower timestrip redraws."),
        ('playheadRepaintTrim', 'Timeline playhead only repaints itself',
         "When the playhead moves, SFM redraws the whole width of the timeline (clips, film strip, motion editor, graph editor curves) every frame. "
         "This only redraws the thin strips where the playhead was and where it is now."),
        ('fastMotionCurves', 'Faster motion editor curves',
         "Moving a control redraws curves in the motion editor, many selections with many curves can drop SFM to ~20fps. "
         "This draws the same lines a lot faster."),
)PY"
    R"PY(        ('#', 'Multicore rendering (experimental)', ''),
        ('multicoreViewport', 'Multicore viewport',
         "Enables multicore rendering which source engine already supports. Only catch is it breaks a lot of stuff in SFM, BUT.."
         "I've added fixes for a lot of them, just be warned stability MAY be affected. I will improve this over time."),
        ('multicoreExport', 'Multicore export',
         "The same multicore rendering but for movie and image sequence exports. Posters aren't affected."
         "Motion blur / depth of field grain can SLIGHTLY come out different each time, but it is very minimal."),
        ('#', 'Export', ''),
        ('asyncImageExport', 'Faster PNG / JPG export (background encoding)',
         "SFM compresses every exported PNG / JPG frame on its main thread, at 4K it can be over 4s a frame which is a huge time waste. "
         "This hands each frame to background threads (one per CPU core) so SFM moves on to the next "
         "frame right away. TGA exports aren't affected."),
        ('externalPngEncoder', 'Use the 64-bit PNG encoder (optifilm_resources/optifilm_encoder.exe)',
         "If optifilm_encoder.exe is there, PNG frames are compressed by it instead: a separate 64-bit program using fpng on "
         "every CPU core, so waiting frames don't use SFM's own (32-bit) memory and exports keep up with rendering. "
         "Without it, frames are compressed inside SFM with up to ~160MB of frames waiting."),
           ('fastExport', 'Faster movie export (PNG and MP4)',
     "SFM normally waits on your GPU after every single frame, and redraws its whole UI each time too. "
     "This lets it start the next frame right away and stops the UI redraws while exporting, so it's a lot faster (up to ~5x in light scenes). "
     "The preview is hidden by default, you can toggle Show preview in the progress window. "
     "Doesn't affect the look of the final output. (Needs the 64-bit PNG encoder on)"),
        ('fastPngCompression', 'Fast PNG compression (bigger files)',
         "Uses the fastest PNG compression: faster to write, files are bigger (not by much tbh). Image quality is "
         "the same, PNG is lossless either way."),
        ('#', 'Camera', ''),
        ('cameraMouseFix', 'Camera uses mouse raw input',
         "Uses the raw mouse movement for orbit / fly / look, so if your mouse is set to a high polling rate it won't make the camera jump."),
        ('cameraMouseSpeed', 'Raw input camera speed %',
         "100 = same speed as SFM's normal camera."),
        ('cameraMouseSmoothMs', 'Raw input camera smoothing ms',
         "0 = off. Spreads every mouse step over this many ms of frame. "
         "Around 6-8 is a nice balance."),
        ('cameraFovSync', 'Camera FOV in sync with movement',
         "During playback and scrubbing SFM renders each frame with the camera's FOV from the frame before, "
         "so moving and zooming the camera at the same time stutters. This brings the FOV up to date before the frame is drawn."),
        ('#', 'Stability and misc', ''),
        ('fastModelPicker', 'Faster model picker loading',
         "The first time the model picker opens, SFM goes through every model file a little bit each frame and asks for each one which "
         "folder it's in. This lists each folder's files directly instead, so the list fills much faster. On by default."),
        ('memclear', 'Free memory after model viewer closure',
         "Unloads unused materials when the model viewer is closed."),
        ('stopMDLCrash', 'Prevent model loader menu crashes',
         "Shows a warning instead of crashing when a model's animation evaluation faults."),
        ('skipResMsg', 'Skip the resolution message', 'Skips the resolution warning when SFM is set to a higher resolution than your display. Applies on restart.'),
        ('f6AllToggle', 'F6 turns live options off / on',
         "Press F6 to turn live options off, then again to enable them, including experimental multicore rendering "
         "and faster volumetric lights for both the viewport and exports. All on uses temporal AO. "
         "F6 leaves the Avg FPS counter on or off as configured and starts a fresh average after each switch. "
         "It keeps your output format and saved settings. Use it outside export setup and rendering. "
         "Changing a setting or restarting restores your saved options."),
        ('avgFpsCounter', 'Avg FPS counter',
         "The Avg FPS (for playback only) label in the status bar."),
        ('#', 'Debug', ''),
        ('warnOverlay', 'Crash warning on the model picker',
         "Shows a red \"This MDL will crash SFM if loaded!\" note next to Open on the model picker "
         "(with Prevent model loader menu crashes on)."),
    ]
    # number settings, always a number box (a value of 0/1 would otherwise look like a checkbox)
    NUMBERS = {'smartKeyDrag_minMs', 'pathPulseHz', 'uiPlaybackCapHz', 'aoTemporalPercent', 'elementViewerCapHz', 'controlSliderCapHz', 'cameraMouseSpeed', 'cameraMouseSmoothMs'}
    # number settings that take decimals: (min, max, step)
    DECIMALS = {'aoTemporalPercent': (0.5, 100.0, 0.5)}
    # options shown as a dropdown, the value saved is the index
    CHOICES = {'aoResolution': ['Auto', 'Half', 'Full']}
    # only one of each pair can be on, checking one unchecks the other
    EXCLUSIVE = [('aoHalfRes', 'aoHalfResRaw')]
    # Settings window text size in px (SFM's default is 11)
    SETTINGS_FONT_PX = 14.5
    SUBS = {
        'volumetricFast': 'volumetricSinglePass',
        'uiPlaybackCapHz': 'uiPlaybackCap',
        'cameraMouseSpeed': 'cameraMouseFix',
        'cameraMouseSmoothMs': 'cameraMouseFix',
        'aoTemporalPercent': 'aoHalfRes',
        'smartKeyDrag_minMs': 'smartKeyDrag',
        'pathPulseHz': 'pathPulseLimit',
        'elementViewerCapHz': 'elementViewerCap',
        'controlSliderCapHz': 'controlSliderCap',
    }

    # workshop/addons/optifilm_resources/changelog.txt
    #   [new] / [old]   sections, one line per bullet, **text** = bold
    #   indented line   sub bullet
    #   empty line      gap
    #   fontsize=13     text size in px (default 11)
    LOG_FILE = os.path.join(os.path.dirname(os.path.dirname(CFG)), 'optifilm_resources', 'changelog.txt')

    def read_changelog():
        try:
            return open(LOG_FILE).read()
        except IOError:
            return None

    # returns (html, font size)
    def changelog_html(raw):
        import cgi, re
        size = 11
        if raw is None:
            return ('<p>No change log found.<br>Expected it at:<br><code>%s</code></p>' % cgi.escape(LOG_FILE), size)
        # each section = list of [entry, [sub entries]], None = gap
        sections = {'new': [], 'old': []}
        current_section = 'new'
        for raw_line in raw.splitlines():
            line = raw_line.strip()
            if not line:
                items = sections[current_section]
                if items and items[-1] is not None:
                    items.append(None)
                continue
            if line.lower().replace(' ', '').startswith('fontsize='):
                try:
                    size = max(6, min(48, int(line.split('=', 1)[1].strip())))
                except ValueError:
                    pass
                continue
            if line.lower() in ('[new]', '[old]'):
                current_section = line.lower()[1:-1]
                continue
            if line.startswith('- '):
                line = line[2:]
            text = re.sub(r'\*\*(.+?)\*\*', r'<b>\1</b>', cgi.escape(line))
            items = sections[current_section]
            if raw_line[:1] in (' ', '\t') and items and items[-1] is not None:
                items[-1][1].append(text)  # indented: under the entry above
            else:
                items.append([text, []])

        def block(title, items):
            while items and items[-1] is None:
                items.pop()  # trailing empty lines
            if not items:
                return '<h3>%s</h3><p><i>Nothing listed.</i></p>' % title
            # one list, entry after a gap gets a line of space above it (separate lists made the gap way too big)
            html, gap = '', False
            for item in items:
                if item is None:
                    gap = True
                    continue
                text, subs = item
                nested = '<ul>%s</ul>' % ''.join('<li>%s</li>' % s for s in subs) if subs else ''
                style = ' style="margin-top:%dpx"' % size if gap else ''
                html += '<li%s>%s%s</li>' % (style, text, nested)
                gap = False
            return '<h3>%s</h3><ul>%s</ul>' % (title, html)
        return (block('New updates for this version', sections['new']) + block('Old changes', sections['old']), size)

    def read_cfg():
        vals = {}
        try:
            for line in open(CFG):
                line = line.strip()
                if line and not line.startswith('#') and '=' in line:
                    k, v = line.split('=', 1)
                    vals[k] = v
        except IOError:
            pass
        return vals

    def write_cfg(new):
        try:
            lines = open(CFG).read().splitlines()
        except IOError:
            lines = []
        done = set()
        out = []
        for line in lines:
            k = line.split('=', 1)[0].strip()
            if '=' in line and not line.lstrip().startswith('#') and k in new:
                out.append('%s=%s' % (k, new[k]))
                done.add(k)
            else:
                out.append(line)
        for k in sorted(new):
            if k not in done:
                out.append('%s=%s' % (k, new[k]))
        f = open(CFG, 'w')
        f.write('\n'.join(out) + '\n')
        f.close()

)PY" R"PY(
    class Settings(QtGui.QDialog):
        def __init__(self, parent):
            QtGui.QDialog.__init__(self, parent)
            self.setWindowTitle('Optifilm Settings')
            self.resize(700, 680)
            # stylesheet, not setFont, SFM's own stylesheet would win over a font
            # setting names bold: the checkboxes + the labels in front of number boxes / dropdowns
            self.setStyleSheet('QWidget { font-size: %dpx; } QCheckBox, QLabel#optName { font-weight: bold; }'
                               ' QLabel#optHeader { font-weight: bold; font-size: %dpx; color: #9ec3e6; padding: 2px 0 4px 0; }'
                               % (SETTINGS_FONT_PX, SETTINGS_FONT_PX + 4))

            def name_label(text):
                l = QtGui.QLabel(text)
                l.setObjectName('optName')
                return l
            lay = QtGui.QVBoxLayout(self)
            lay.addWidget(QtGui.QLabel('Changes apply right away. Cancel puts back what you had when this opened.'))
            scroll = QtGui.QScrollArea()
            scroll.setWidgetResizable(True)
            inner = QtGui.QWidget()
            col = QtGui.QVBoxLayout(inner)
            vals = read_cfg()
            # the boxes show the saved settings. F6 flips things without touching the cfg,
            # showing those here would get them saved with the next change, so they only get a note
            flipped = False
            multicore_available = True
            try:
                import ctypes
                plugin = ctypes.CDLL(DLL)
                multicore_available = bool(plugin.Optifilm_MulticoreAvailable())
                live = plugin.Optifilm_GetOption
                live.restype = ctypes.c_int
                for k in vals:
                    if vals[k] in ('0', '1') and live(k) in (0, 1) and live(k) != int(vals[k]):
                        flipped = True
            except Exception:
                pass
            if flipped:
                note = QtGui.QLabel('Some options are flipped right now (F6). '
                                    'This shows your saved settings, changing one puts them all back.')
                note.setWordWrap(True)
                note.setStyleSheet('color: #e6c06a;')
                lay.addWidget(note)
            known = [o[0] for o in OPTIONS]
            # never shown: cfg only keys, and the ones the Export Movie window has checkboxes for
            hidden = ('flushAfterGpuSync', 'volumetricFastExport', 'videoExport', 'videoQuality', 'exportPreview')
            unknown = [(k, k, '') for k in sorted(vals) if k not in known and k not in hidden and not k.endswith('_deprecated')]
            rows = list(OPTIONS) + ([('#', 'Other', '')] + unknown if unknown else [])
            self.edits = {}
            first_header = True
            for key, label, desc in rows:
                if key == '#':
                    # category: a line, then the name
                    if not first_header:
                        col.addSpacing(10)
                    first_header = False
                    line = QtGui.QFrame()
                    line.setFrameShape(QtGui.QFrame.HLine)
                    line.setFrameShadow(QtGui.QFrame.Sunken)
                    col.addWidget(line)
                    head = QtGui.QLabel(label)
                    head.setObjectName('optHeader')
                    col.addWidget(head)
                    continue
                if key not in vals:
                    continue  # not in this build's config
                v = vals[key]
                box = QtGui.QWidget()
                bl = QtGui.QVBoxLayout(box)
                bl.setContentsMargins(28 if key in SUBS else 0, 4, 0, 4)
                bl.setSpacing(1)
                if key in CHOICES:
                    row = QtGui.QHBoxLayout()
                    row.addWidget(name_label(label))
                    w = QtGui.QComboBox()
                    w.addItems(CHOICES[key])
                    try:
                        w.setCurrentIndex(max(0, min(int(v), len(CHOICES[key]) - 1)))
                    except ValueError:
                        pass
                    row.addWidget(w)
                    row.addStretch(1)
                    bl.addLayout(row)
                elif v in ('0', '1') and key not in NUMBERS:
                    w = QtGui.QCheckBox(label)
                    w.setChecked(v == '1')
                    if key in ('multicoreViewport', 'multicoreExport') and not multicore_available:
                        w.setEnabled(False)
                        w.setText(label + ' (unavailable)')
                        desc = 'Multicore setup failed. Check the SFM console for details. Your saved setting is preserved.'
                    bl.addWidget(w)
                else:
                    row = QtGui.QHBoxLayout()
                    row.addWidget(name_label(label))
                    if key in DECIMALS:
                        lo, hi, step = DECIMALS[key]
                        w = QtGui.QDoubleSpinBox()
                        w.setDecimals(1)
                        w.setRange(lo, hi)
                        w.setSingleStep(step)
                    else:
                        w = QtGui.QSpinBox()
                        w.setRange(1, 1000)
                    try:
                        w.setValue(float(v) if key in DECIMALS else int(float(v)))
                    except ValueError:
                        pass
                    row.addWidget(w)
                    row.addStretch(1)
                    bl.addLayout(row)
                if desc:
                    d = QtGui.QLabel(desc)
                    d.setWordWrap(True)
                    d.setStyleSheet('color: gray;')
                    d.setContentsMargins(20, 0, 0, 0)
                    bl.addWidget(d)
                col.addWidget(box)
                self.edits[key] = (w, box)
            col.addStretch(1)
            scroll.setWidget(inner)
            lay.addWidget(scroll)
            for sub, parent_key in SUBS.items():
                if sub in self.edits and parent_key in self.edits:
                    pw = self.edits[parent_key][0]
                    sb = self.edits[sub][1]
                    sb.setEnabled(pw.isChecked())
                    pw.toggled.connect(sb.setEnabled)
            for a_key, b_key in EXCLUSIVE:
                if a_key in self.edits and b_key in self.edits:
                    wa = self.edits[a_key][0]
                    wb = self.edits[b_key][0]
                    wa.toggled.connect(lambda on, w=wb: on and w.setChecked(False))
                    wb.toggled.connect(lambda on, w=wa: on and w.setChecked(False))
            # every change is written + applied right away, Cancel goes back to how it was when this opened
            self.original = self.values()
            self.warned = False
            for key, (w, box) in self.edits.items():
                if isinstance(w, QtGui.QCheckBox):
                    w.toggled.connect(lambda *a: self.apply(self.values()))
                elif isinstance(w, QtGui.QComboBox):
                    w.currentIndexChanged.connect(lambda *a: self.apply(self.values()))
                else:
                    w.valueChanged.connect(lambda *a: self.apply(self.values()))
            # Close has to be an accept button, Qt's standard Close is a reject one and would fire revert too
            buttons = QtGui.QDialogButtonBox()
            buttons.addButton('Done', QtGui.QDialogButtonBox.AcceptRole)
            buttons.addButton(QtGui.QDialogButtonBox.Cancel)
            buttons.accepted.connect(self.accept)
            buttons.rejected.connect(self.revert)
            lay.addWidget(buttons)

        def values(self):
            new = {}
            for key, (w, box) in self.edits.items():
                if isinstance(w, QtGui.QCheckBox):
                    new[key] = '1' if w.isChecked() else '0'
                elif isinstance(w, QtGui.QComboBox):
                    new[key] = str(w.currentIndex())
                else:
                    new[key] = str(w.value())
            return new

        def apply(self, new):
            try:
                write_cfg(new)
            except IOError as e:
                if not self.warned:
                    self.warned = True
                    QtGui.QMessageBox.warning(self, 'Optifilm', 'Could not save %s:\n%s' % (CFG, e))
                return
            # tell optifilm to reread the cfg, falls back to a restart if that fails
            try:
                import ctypes
                ctypes.CDLL(DLL).Optifilm_ApplyConfig()
            except Exception:
                if not self.warned:
                    self.warned = True
                    QtGui.QMessageBox.information(self, 'Optifilm', 'Saved. Restart SFM to apply the changes.')

        def revert(self):
            # nothing changed = nothing to put back (and F6's state stays how it is)
            if self.values() != self.original:
                self.apply(self.original)
            self.close()

    class ChangeLog(QtGui.QDialog):
        def __init__(self, parent):
            QtGui.QDialog.__init__(self, parent)
            self.setWindowTitle('Optifilm by an0nymooose - Change Log' + (' (%s)' % VERSION if VERSION else ''))
            self.resize(600, 520)
            lay = QtGui.QVBoxLayout(self)
            text = QtGui.QTextBrowser()  # one scrollable box; the file is read each time it opens
            html, size = changelog_html(read_changelog())
            text.setStyleSheet('QTextBrowser { font-size: %dpx; }' % size)  # over SFM's 11px default
            text.setHtml(html)
            lay.addWidget(text)
            buttons = QtGui.QDialogButtonBox(QtGui.QDialogButtonBox.Close)
            buttons.rejected.connect(self.reject)
            lay.addWidget(buttons)

    def plain(text):
        return text.replace('&', '')

    # find SFM's menu bar (the one with Help)
    bar = None
    window = None
    for top in QtGui.QApplication.topLevelWidgets():
        for mb in top.findChildren(QtGui.QMenuBar):
            if any(plain(a.text()) == 'Help' for a in mb.actions()):
                bar = mb
                break
        if bar is not None:
            # use this as the dialog parent, bar.window() comes back as a QObject and QDialog wont take it
            window = top if isinstance(top, QtGui.QWidget) else None
            break
    if bar is None:
        return  # main window not up yet: try again later

    # Avg FPS label in front of the status bar's "[ Mem:", reads playbackFps.cpp every 250ms
    # goes in as the status bar's first permanent widget so SFM's own labels are never touched
    # False = status bar not up yet, try again later, any error = skip it for good so it cant spam
    def add_avg_fps(top):
        import __main__
        if getattr(__main__, '_optifilm_avgfps', None) is not None:
            return True
        try:
            sbs = [s for s in top.findChildren(QtGui.QStatusBar)
                   if s.metaObject().className() == 'CQTabbedMainStatusBar']
            if not sbs:
                return False
            import ctypes
            from PySide import QtCore
            dll = ctypes.CDLL(DLL)
            get = dll.Optifilm_GetAvgFps
            get.restype = ctypes.c_double
            opt = dll.Optifilm_GetOption
            opt.argtypes = [ctypes.c_char_p]
            avg = QtGui.QLabel('Avg FPS: --')
            avg.setFixedWidth(avg.fontMetrics().width('Avg FPS: 0000.0') + 8)
            sbs[0].insertPermanentWidget(0, avg)
            # avgFpsCounter off (debug setting) = label hidden, nothing repaints
            def tick():
                if opt('avgFpsCounter') == 0:
                    if avg.isVisible():
                        avg.hide()
                    return
                if not avg.isVisible():
                    avg.show()
                v = get()
                avg.setText('Avg FPS: %.1f' % v if v >= 0 else 'Avg FPS: --')
            timer = QtCore.QTimer(avg)
            timer.timeout.connect(tick)
            timer.start(250)
            __main__._optifilm_avgfps = (avg, timer, tick)  # keep the Python objects alive
        except Exception as e:
            __main__._optifilm_avgfps = False
            print('Optifilm: Avg FPS counter not added (%s)' % e)
        return True

    # the menu doesnt wait for the status bar, the check below keeps trying the label until it's there
    add_avg_fps(window if window is not None else top)
    if any(plain(a.text()).startswith('Optifilm') for a in bar.actions()):
        os.environ['OPTIFILM_MENU'] = '1'
        return

    # (new) clears when the menu is opened, (updated) when the change log is opened
    # saves a hash of changelog.txt per marker, new file = markers come back
    import hashlib
    seen_file = os.path.join(os.path.dirname(CFG), 'optifilm_seen.txt')
    raw_log = read_changelog()
    try:
        seen = (open(seen_file).read().split() + ['', ''])[:2]
    except IOError:
        seen = ['', '']
    current = hashlib.md5(raw_log).hexdigest() if raw_log else seen[0]
    if not raw_log:
        seen = [current, current]

    def mark(which):
        seen[which] = current
        try:
            f = open(seen_file, 'w')
            f.write('\n'.join(seen) + '\n')
            f.close()
        except IOError:
            pass

    menu = QtGui.QMenu('Optifilm (new changes)' if seen[0] != current else 'Optifilm', bar)
    settings = menu.addAction('Settings...')
    # not modal so SFM stays usable, owned by SFM's window so it stays on top of it, one at a time
    def open_settings():
        import __main__
        from PySide import QtCore
        d = getattr(__main__, '_optifilm_settings_dlg', None)
        try:
            if d is not None and d.isVisible():
                d.raise_()
                d.activateWindow()
                return
        except RuntimeError:
            pass  # closed and deleted
        d = Settings(window)
        d.setModal(False)
        d.setAttribute(QtCore.Qt.WA_DeleteOnClose)
        __main__._optifilm_settings_dlg = d
        d.show()
    settings.triggered.connect(open_settings)
    log = menu.addAction('Change Log (updated)' if seen[1] != current else 'Change Log')

    def open_log():
        if seen[1] != current:
            log.setText('Change Log')
            mark(1)
        ChangeLog(window).exec_()
    log.triggered.connect(open_log)

    def open_menu():
        if seen[0] != current:
            menu.setTitle('Optifilm')
            mark(0)
    menu.aboutToShow.connect(open_menu)
    bar.addMenu(menu)  # after Help, the last menu

)PY" R"PY(
    # Encoder status under Duration for Movie and PNG image sequences. Movie can open on AVI,
    # so distinguish installation from actual use. Only check while the dialog is active.
    def add_encoder_note():
        import ctypes
        from PySide import QtCore
        state_fn = ctypes.CDLL(DLL).Optifilm_EncoderState
        state_fn.restype = ctypes.c_int
        where = os.path.join(os.path.dirname(DLL), 'optifilm_resources', 'optifilm_encoder.exe')
        slower = ("MP4 (H.265) requires the Optifilm encoder. AVI is unaffected.\n\n"
                  "PNG image sequences still export, but the frames are compressed inside SFM instead: "
                  "slower, and the frames waiting to be written use SFM's own (32-bit) memory.")
        # state -> (text, what the click says, icon, text color)
        TEXT = {
            'movie': ('Optifilm Encoder installed',
                      'Choose MP4 (H.265) from the Format list to use the Optifilm encoder on supported systems.'
                      '\n\nAVI uses SFM\'s own exporter.',
                      QtGui.QStyle.SP_DialogYesButton, '#8fce8f'),
            3: ('Optifilm Encoder enabled',
                'PNG frames get compressed by optifilm_encoder.exe instead of SFM. It\'s a separate 64-bit program '
                'that uses all your CPU cores, so exports are faster and waiting frames don\'t eat SFM\'s memory.\n\n'
                'It runs in the background (hidden) when the export starts, and closes when it\'s done or cancelled.',
                QtGui.QStyle.SP_DialogYesButton, '#8fce8f'),
            1: ('optifilm_encoder.exe missing!',
                'Optifilm\'s 64-bit encoder was not found. Install here:\n\n%s\n\n%s\n\n'
                'Put optifilm_encoder.exe in that folder, the next export uses it '
                '(no restart needed).' % (where, slower),
                QtGui.QStyle.SP_MessageBoxInformation, '#e6c06a'),
            2: ('optifilm_encoder.exe out of date!',
                'The optifilm_encoder.exe in this folder is from an older Optifilm version and is not used:\n\n%s\n\n%s\n\n'
                'Check the Optifilm guide for the link to the latest version and replace the file, the next export '
                'uses it (no restart needed).' % (where, slower),
                QtGui.QStyle.SP_MessageBoxInformation, '#e6c06a'),
        }

        # sits in the empty strip under the Duration row, placed by hand: the window's layout is left alone
        # (and never walked, QLayoutItem objects from PySide take SFM down)
        def place(dlg, note):
            for lab in dlg.findChildren(QtGui.QLabel):
                if lab.isVisible() and lab.text().replace('&', '').strip() == 'Duration':
                    note.adjustSize()
                    note.move(lab.x(), lab.y() + lab.height() + 3)
                    note.raise_()
                    return True
            return False

        def clicked():
            dlg = QtGui.QApplication.activeModalWidget() or QtGui.QApplication.activeWindow()
            note = dlg.findChild(QtGui.QToolButton, 'optifilmEncoderNote') if isinstance(dlg, QtGui.QWidget) else None
            if note is not None:
                QtGui.QMessageBox.information(dlg, 'Optifilm', note.property('encoderDetails'))

        def tick():
            try:
                # some of SFM's windows come back as a bare QObject, those have no title to ask for
                dlg = QtGui.QApplication.activeModalWidget() or QtGui.QApplication.activeWindow()
                if not isinstance(dlg, QtGui.QWidget) or not dlg.windowTitle().startswith('Export Movie'):
                    return
                note = dlg.findChild(QtGui.QToolButton, 'optifilmEncoderNote')
                state = state_fn()
                if note is None:
                    if not state:
                        return
                    note = QtGui.QToolButton(dlg)
                    note.setObjectName('optifilmEncoderNote')
                    note.setToolButtonStyle(QtCore.Qt.ToolButtonTextBesideIcon)
                    note.setAutoRaise(True)
                    note.setCursor(QtCore.Qt.PointingHandCursor)
                    note.setIconSize(QtCore.QSize(14, 14))
                    note.setFixedHeight(20)
                    note.setToolTip('Click for details')
                    note.clicked.connect(clicked)
                    note.hide()
                texts = [c.currentText() for c in dlg.findChildren(QtGui.QComboBox) if c.isVisible()]
                movie = 'Movie' in texts
                show = state in TEXT and (movie or ('Image Sequence' in texts and 'PNG' in texts))
                if show:
                    label, details, icon, color = TEXT['movie' if movie and state == 3 else state]
                    if note.text() != label:
                        note.setProperty('encoderDetails', details)
                        note.setText(label)
                        note.setIcon(note.style().standardIcon(icon))
                        note.setStyleSheet('QToolButton { color: %s; border: none; padding: 0; }' % color)
                show = show and place(dlg, note)  # no Duration row = not the window we know, stays hidden
                if note.isVisible() != show:
                    note.setVisible(show)
            except Exception as e:
                timer.stop()
                print('Optifilm: encoder note skipped (%s)' % e)
        timer = QtCore.QTimer(menu)
        timer.timeout.connect(tick)
        timer.start(500)
        return (timer, tick, clicked)

)PY" R"PY(
    # Export Movie window: faster volumetric lights on / off for exports, in More Options > Render Settings under
    # Ambient Occlusion, (i) = why it's a choice. saved in the cfg, off until someone turns it on
    def add_volumetric_box():
        import ctypes
        from PySide import QtCore
        optifilm = ctypes.CDLL(DLL)
        optifilm.Optifilm_GetOption.restype = ctypes.c_int
        KEY = 'volumetricFastExport'
        WHY = ("Renders volumetric lights a lot faster, but the exported frame isn't exactly the same as native SFM pixel for pixel, but honestly it is very hard to notice in simple scenes. Complex scenes with many volumetric lights can appear buggy, so just turn it off if thats the case.\n\n"
               "The light beams are worked out at half resolution, with fewer slices per motion blur sample. "
               "Higher samples = hard to notice, Fewer = grainy-ish (or progressive refinement off) .\n\n"
               "Time savings scale with the amount of volumetric lights you have. 1 vol light cut by 5-13% of time. 5 lights render time was cut by 50%.\n"
               "Off: default SFM volumetric lighting.\n\n")
        NEEDS = "\n\nGreyed out because 'Volumetric lights in one pass' is off in Optifilm > Settings, this needs it."

        def one_pass():
            return optifilm.Optifilm_GetOption('volumetricSinglePass') == 1

        def export_window():
            dlg = QtGui.QApplication.activeModalWidget() or QtGui.QApplication.activeWindow()
            # some of SFM's windows come back as a bare QObject, those have no title to ask for
            return dlg if isinstance(dlg, QtGui.QWidget) and dlg.windowTitle().startswith('Export Movie') else None

        def toggled(on):
            optifilm.Optifilm_SetOption(KEY, 1 if on else 0)
            try:
                write_cfg({KEY: '1' if on else '0'})
            except IOError as e:
                print('Optifilm: could not save %s (%s)' % (KEY, e))

        def why():
            QtGui.QMessageBox.information(export_window(), 'Optifilm', WHY + ('' if one_pass() else NEEDS))

        def tick():
            try:
                dlg = export_window()
                if dlg is None:
                    return
                # only there while that tab is, nothing to do before
                ao = [c for c in dlg.findChildren(QtGui.QCheckBox) if c.isVisible() and c.text().replace('&', '') == 'Ambient Occlusion']
                if not ao:
                    return
                ao = ao[0]
                # once and kept: when PySide's object for the page goes away, ao and everything else on it is dead too
                page = ao.parentWidget()
                box = dlg.findChild(QtGui.QCheckBox, 'optifilmFastVolumetrics')
                info = dlg.findChild(QtGui.QToolButton, 'optifilmFastVolumetricsInfo')
                if box is None:
                    box = QtGui.QCheckBox('Faster volumetric lights', page)
                    box.setObjectName('optifilmFastVolumetrics')
                    box.setToolTip('Faster export, slightly different looking light beams. Click the icon for details')
                    box.setChecked(optifilm.Optifilm_GetOption(KEY) == 1)
                    box.toggled.connect(toggled) # clicked comes without the bool here
                    box.hide()
                    info = QtGui.QToolButton(page)
                    info.setObjectName('optifilmFastVolumetricsInfo')
                    info.setIcon(info.style().standardIcon(QtGui.QStyle.SP_MessageBoxInformation))
                    info.setIconSize(QtCore.QSize(14, 14))
                    info.setFixedSize(20, 20)
                    info.setAutoRaise(True)
                    info.setStyleSheet('QToolButton { border: none; padding: 0; }')
                    info.setCursor(QtCore.Qt.PointingHandCursor)
                    info.setToolTip('Why is this optional?')
                    info.clicked.connect(why)
                    info.hide()
                box.setEnabled(one_pass())
                # the free space under the tab's last row, same distance as between its other rows
                box.setFixedHeight(20)
                box.adjustSize()
                y = ao.y() + (ao.height() - 20) // 2 + 27
                box.move(ao.x(), y)
                info.move(box.x() + box.width() + 4, y)
                box.show()
                info.show()
            except Exception as e:
                timer.stop()
                print('Optifilm: volumetric checkbox skipped (%s)' % e)
        timer = QtCore.QTimer(menu)
        timer.timeout.connect(tick)
        timer.start(500)
        return (timer, tick, toggled, why)

)PY" R"PY(
    # Export Movie window: an MP4 entry in the Format list of Export: Movie. it carries PNG's number, so SFM renders the
    # frames like a PNG image sequence (+ a wav when Audio is checked), videoExport makes the encoder turn them into the video
    def add_video_format():
        import ctypes, time
        from PySide import QtCore
        optifilm = ctypes.CDLL(DLL)
        optifilm.Optifilm_GetOption.restype = ctypes.c_int
        optifilm.Optifilm_VideoState.restype = ctypes.c_int
        KEY, MP4, PNG = 'videoExport', 'MP4 (H.265)', 5
        QUALITY = 'videoQuality'
        TIP = ("H265 .mp4, a bit faster than image sequence PNG files.")
        now = {}

        def find(dlg, *texts):
            for c in dlg.findChildren(QtGui.QComboBox):
                if any(c.findText(t) >= 0 for t in texts):
                    return c
            return None

        def is_mp4():
            return now['kind'].currentText() == 'Movie' and now['format'].currentText() == MP4

        def add_quality(dlg):
            # Use our own row over the QuickTime hint. Don't walk SFM's QLayoutItems.
            fmt = now['format']
            hint = next((w for w in dlg.findChildren(QtGui.QLabel) if 'quicktime' in w.text().lower()), None)
            audio = next((w for w in dlg.findChildren(QtGui.QCheckBox) if w.text().replace('&', '').strip() == 'Audio'), None)
            panel = QtGui.QWidget(dlg)
            panel.setObjectName('optifilmVideoQuality')
            panel.hide()
            row = QtGui.QHBoxLayout(panel)
            row.setContentsMargins(0, 0, 0, 0)
            row.setSpacing(6)
            label = QtGui.QLabel('Quality', panel)
            slider = QtGui.QSlider(QtCore.Qt.Horizontal, panel)
            slider.setMinimumHeight(18)
            spin = QtGui.QSpinBox(panel)
            label.setBuddy(spin)
            spin.setSuffix('%')
            slider.setRange(0, 100)
            spin.setRange(0, 100)
            slider.valueChanged.connect(spin.setValue)
            spin.valueChanged[int].connect(slider.setValue)
            spin.setValue(now['oldQuality'])
            row.addWidget(label)
            row.addWidget(slider, 1)
            row.addWidget(spin)
            panel.setToolTip('Higher quality usually makes larger MP4 files. Default 85%. Even 100% uses compression.')

            def place(*args):
                if not now or now.get('dlg') is not dlg:
                    return
                if not is_mp4():
                    panel.hide()
                    if hint is not None and now.pop('restoreHint', False):
                        hint.show()
                    return
                pos = fmt.mapTo(dlg, QtCore.QPoint(0, 0))
                x = pos.x() + fmt.width() + 12
                if audio is not None:
                    x = max(x, audio.mapTo(dlg, QtCore.QPoint(0, 0)).x() + audio.sizeHint().width() + 12)
                else:
                    x += 62
                width = min(278, dlg.width() - x - 12)
                if width < panel.minimumSizeHint().width():
                    panel.hide()
                    return  # the dialog hasn't been laid out yet
                if hint is not None and not hint.isHidden():
                    now['restoreHint'] = True
                    hint.hide()
                height = max(fmt.height(), panel.sizeHint().height())
                panel.setGeometry(x, pos.y() + (fmt.height() - height) // 2, width, height)
                panel.show()
                panel.raise_()

            # The constructor runs before the first layout. Follow More Options and resizes too.
            timer = QtCore.QTimer(dlg)
            timer.timeout.connect(place)
            fmt.currentIndexChanged[int].connect(place)
            now.update(quality=spin, qualityTimer=timer, qualityPlace=place)
            timer.start(200)
            place()

        # right after SFM filled the format list: Movie has AVI in it, ours goes under it
        def refilled():
            kind, fmt = now['kind'], now['format']
            if kind.currentText() == 'Movie' and fmt.findText('AVI') >= 0 and fmt.findText(MP4) < 0 and optifilm.Optifilm_VideoState() == 3:
                fmt.addItem(MP4, PNG)
                fmt.setItemData(fmt.count() - 1, TIP, QtCore.Qt.ToolTipRole)

        # SFM is about to store what's picked, also the first thing the Export button does
        def picked():
            on = int(is_mp4())
            if on and 'quality' in now:
                optifilm.Optifilm_SetOption(QUALITY, now['quality'].value())
            if optifilm.Optifilm_GetOption(KEY) != on:
                optifilm.Optifilm_SetOption(KEY, on)

        def closed(result):
            if not now:
                return
            if 'qualityTimer' in now:
                now['qualityTimer'].stop()
            on = optifilm.Optifilm_GetOption(KEY)
            changes = {}
            if not result or not on:
                optifilm.Optifilm_SetOption(QUALITY, now['oldQuality'])
            elif optifilm.Optifilm_GetOption(QUALITY) != now['oldQuality']:
                changes[QUALITY] = str(optifilm.Optifilm_GetOption(QUALITY))
            if not result:
                optifilm.Optifilm_SetOption(KEY, now['was'])
            elif on != now['was']:
                changes[KEY] = str(on)
            now.clear()
            if changes:
                try:
                    write_cfg(changes)
                except IOError as e:
                    print('Optifilm: could not save movie settings (%s)' % e)

        # the window was just made, it isn't shown yet
        def opened():
            now.clear()
            dlg = [w for w in QtGui.QApplication.topLevelWidgets()
                   if isinstance(w, QtGui.QWidget) and w.windowTitle().startswith('Export Movie') and not w.property('optifilmFormat')][0]
            dlg.setProperty('optifilmFormat', True)
            for i in range(40): # the check takes half a second, only matters right after SFM started
                if optifilm.Optifilm_VideoState() != 1:
                    break
                time.sleep(0.05)
            # dlg is kept too, without it PySide drops the dropdowns
            now.update(dlg=dlg, kind=find(dlg, 'Image Sequence'), format=find(dlg, 'AVI', 'PNG'),
                       was=optifilm.Optifilm_GetOption(KEY), oldQuality=optifilm.Optifilm_GetOption(QUALITY))
            QtCore.QObject.connect(dlg, QtCore.SIGNAL('finished(int)'), closed) # PySide only sees a QWidget
            refilled()
            # the last export was an .mp4: SFM remembered PNG and shows it as an image sequence
            if now['was'] == 1 and now['kind'].currentText() == 'Image Sequence' and now['format'].currentText() == 'PNG' and optifilm.Optifilm_VideoState() == 3:
                now['kind'].setCurrentIndex(now['kind'].findText('Movie'))
                now['format'].setCurrentIndex(now['format'].findText(MP4))
            try:
                add_quality(dlg)
            except Exception as e:
                print('Optifilm: quality selector skipped (%s)' % e)
            picked()

        # exportWindow.cpp calls this
        def event(what):
            try:
                if what == 'opened':
                    opened()
                elif now:
                    {'refilled': refilled, 'picked': picked}[what]()
            except Exception as e:
                now.clear()
                optifilm.Optifilm_SetOption(KEY, 0)
                print('Optifilm: MP4 format skipped (%s)' % e)
        optifilm.Optifilm_VideoState() # starts the check, so it's done long before the window opens
        return event

)PY" R"PY(
    # export progress window, called from its constructor: small without the picture, a checkbox brings it back
    def progress_window():
        import ctypes
        from PySide import QtCore
        optifilm = ctypes.CDLL(DLL)
        KEY = 'exportPreview'
        try:
            dlg = [w for w in QtGui.QApplication.topLevelWidgets()
                   if isinstance(w, QtGui.QWidget) and w.windowTitle().startswith('Movie Layoff') and not w.property('optifilmPreview')][0]
            lay = dlg.layout()
            space = lay.itemAt(0).spacerItem()  # SFM paints the picture over it
            full = space.sizeHint()
            fixed = QtGui.QSizePolicy.Fixed
            dlg.setProperty('optifilmPreview', True)

            def fit(on):
                # around where its middle was, inside the screen
                was = dlg.frameGeometry()
                space.changeSize(full.width() if on else 480, full.height() if on else 0, fixed, fixed)
                lay.invalidate()
                lay.activate()
                if dlg.isVisible():
                    frame, screen = dlg.frameGeometry(), QtGui.QApplication.desktop().availableGeometry(was.center())
                    frame.moveCenter(was.center())
                    dlg.move(max(screen.left(), min(frame.left(), screen.right() - frame.width() + 1)),
                             max(screen.top(), min(frame.top(), screen.bottom() - frame.height() + 1)))
                dlg.update()

            def toggled(on):
                optifilm.Optifilm_SetOption(KEY, 1 if on else 0)
                fit(on)
                try:
                    write_cfg({KEY: '1' if on else '0'})
                except IOError as e:
                    print('Optifilm: could not save %s (%s)' % (KEY, e))

            box = QtGui.QCheckBox('Show preview')
            box.setToolTip('Shows the frames while they export. The export takes a bit longer.')
            box.setChecked(optifilm.Optifilm_GetOption(KEY) == 1)
            box.toggled.connect(toggled)
            lay.insertWidget(lay.count() - 1, box)  # above Cancel
            fit(box.isChecked())
            __main__._optifilm_progress_keep = (dlg, lay, space, box, fit, toggled)
        except Exception as e:
            print('Optifilm: export preview box skipped (%s)' % e)

    import __main__
    __main__._optifilm_progress = progress_window
    # once per SFM run, the menu can get added again (SFM rebuilt its menu bar) but these hang off the export window
    if not getattr(__main__, '_optifilm_extras', False):
        __main__._optifilm_extras = True
        try:
            __main__._optifilm_encoder_note = add_encoder_note()
            __main__._optifilm_export = add_video_format()
            __main__._optifilm_volumetric_box = add_volumetric_box()
        except Exception as e:
            print('Optifilm: export window extras not added (%s)' % e)
    __main__._optifilm_menu = menu  # keep the Python objects alive
    os.environ['OPTIFILM_MENU'] = '1'

# an error here would come back on every try, print it once
try:
    _of_main()
except Exception as e:
    import __main__
    if getattr(__main__, '_optifilm_menu_error', None) != str(e):
        __main__._optifilm_menu_error = str(e)
        import traceback
        traceback.print_exc()
)PY";

static std::string g_code;

static void Replace(std::string& s, const std::string& what, const std::string& with)
{
    for (size_t p = s.find(what); p != std::string::npos; p = s.find(what, p + with.size()))
        s.replace(p, what.size(), with);
}

static std::string MenuState()
{
    char state[16] = {};
    GetEnvironmentVariableA("OPTIFILM_MENU", state, sizeof(state));
    return state;
}

// SFM builds its menu bar with QMenuBar::addMenu (ifm.dll, the main window's constructor, and again if it ever rebuilds
// the menus) and puts its status bar in with QMainWindow::setStatusBar. both hooked: right after either one the script
// runs once 0.5 s later (not inside SFM's constructor, and the menus are all in by then), it adds what's missing
// and does nothing otherwise.
// no polling. our own addMenu comes through here too, that run just finds the menu already there
static SafetyHookInline g_addMenuHook, g_setStatusBarHook;
static bool g_pending = false, g_logged = false;

static void CALLBACK RunMenuScript(HWND, UINT, UINT_PTR id, DWORD)
{
    if (!PythonReady())
        return; // python isnt up yet (the menu bar can come first), same timer tries again in 0.5 s
    KillTimer(nullptr, id);
    g_pending = false;
    SetEnvironmentVariableA("OPTIFILM_MENU", nullptr);
    if (!RunPythonString(g_code.c_str()))
    {
        // the script itself is broken (syntax error, the traceback is in the console), trying again wont fix it
        g_addMenuHook = {};
        g_setStatusBarHook = {};
        LOG("Optifilm menu not added: the menu script has an error, see the python error above\n");
        return;
    }
    const std::string state = MenuState();
    if (state == "1" && !g_logged)
        LOG("Optifilm menu added\n");
    else if (state == "nopyside" && !g_logged)
        LOG("Optifilm menu not added (PySide not available)\n");
    g_logged = g_logged || !state.empty();
}

static void Schedule()
{
    if (!g_pending)
        g_pending = SetTimer(nullptr, 0, 500, RunMenuScript) != 0;
}

static void* __fastcall hkAddMenu(void* bar, void*, void* menu)
{
    void* action = g_addMenuHook.thiscall<void*>(bar, menu);
    Schedule();
    return action;
}

static void __fastcall hkSetStatusBar(void* window, void*, void* statusBar)
{
    g_setStatusBarHook.thiscall<void>(window, statusBar);
    Schedule();
}

// hooks missing (another Qt build?): the old way, try every 0.5 s until the menu is in
static void CALLBACK PollMenu(HWND, UINT, UINT_PTR id, DWORD)
{
    if (!PythonReady())
        return;
    if (!RunPythonString(g_code.c_str()))
    {
        KillTimer(nullptr, id);
        LOG("Optifilm menu not added: the menu script has an error, see the python error above\n");
        return;
    }
    const std::string state = MenuState();
    if (state == "1" || state == "nopyside")
    {
        KillTimer(nullptr, id);
        LOG("Optifilm menu %s\n", state == "1" ? "added" : "not added (PySide not available)");
    }
}

// full path of optifilm_v1e.dll
static std::string DllPath()
{
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&DllPath), &self);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(self, path, MAX_PATH);
    return path;
}

// get "v1e" from optifilm_v1e.dll
static std::string Version()
{
    std::string name = DllPath();
    name = name.substr(name.find_last_of("\\/") + 1);
    const size_t us = name.find('_'), dot = name.rfind('.');
    return us != std::string::npos && dot != std::string::npos && dot > us ? name.substr(us + 1, dot - us - 1) : "";
}

bool InstallOptifilmMenu(const std::string& configPath)
{
    std::string cfg = configPath;
    for (char& c : cfg)
        if (c == '\\')
            c = '/';
    g_code = kScript;
    Replace(g_code, "%CFG%", cfg);
    Replace(g_code, "%VER%", Version());
    Replace(g_code, "%DLL%", DllPath());
    SetEnvironmentVariableA("OPTIFILM_MENU", nullptr);
    HMODULE gui = GetModuleHandleA("QtGui4.dll");
    void* addMenu = gui ? reinterpret_cast<void*>(GetProcAddress(gui, "?addMenu@QMenuBar@@QAEPAVQAction@@PAVQMenu@@@Z")) : nullptr;
    void* setStatusBar = gui ? reinterpret_cast<void*>(GetProcAddress(gui, "?setStatusBar@QMainWindow@@QAEXPAVQStatusBar@@@Z")) : nullptr;
    if (addMenu && setStatusBar)
    {
        g_addMenuHook = safetyhook::create_inline(addMenu, reinterpret_cast<void*>(&hkAddMenu));
        g_setStatusBarHook = safetyhook::create_inline(setStatusBar, reinterpret_cast<void*>(&hkSetStatusBar));
    }
    if (g_addMenuHook && g_setStatusBarHook)
    {
        atexit([] {
            ForgetIfTargetUnloaded(g_addMenuHook);
            ForgetIfTargetUnloaded(g_setStatusBarHook);
        });
        Schedule(); // in case the main window is up already
        return true;
    }
    g_addMenuHook = {};
    g_setStatusBarHook = {};
    LOG("Optifilm menu: Qt hooks not installed, looking for the menu bar every 0.5 s\n");
    return SetTimer(nullptr, 0, 500, PollMenu) != 0; // thread timer, SFM's main thread message pump runs it
}
// -----------------------------------------------------------------------------
