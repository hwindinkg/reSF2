@echo off
rem ============================================================================
rem  play_debug.cmd - the SAME launch as play.cmd, but boots a fight (FIRST BOSS
rem  by default) with EVERY trace on, so the developer can analyse YOUR fight:
rem
rem    fight_log.txt        - per frame: [anchor] (model position, clip
rem                           placement, drawn-pose COM, solver state), [pos],
rem                           [align], [cap], [ragdoll]/[rdseed], hits, wall
rem                           reactions, stretched triangles, cloth edges
rem    native_pose.jsonl    - EVERY bone of BOTH fighters, EVERY fight frame
rem    native_state.jsonl   - fight state (rules, callouts, capsules, AI)
rem    native_audio.jsonl   - the audio event stream for the same frames
rem    summary.txt          - a first-pass COM-jump table (so you can see the
rem                           event was captured) - optional, needs python
rem
rem  HOW TO USE: run it, play the fight (hit, THROW, push into a wall, get
rem  knocked down), close the window. The script then zips the folder and
rem  prints its path - send that zip.
rem
rem  Usage:
rem    play_debug.cmd                     first boss (BOSS_LYNX, bamboo grove)
rem    play_debug.cmd story               NORMAL boot (dojo -> map -> story), so the
rem                                       quest/dialog/flow path runs with the same
rem                                       traces (no `--fight`: no direct-boot fight)
rem    play_debug.cmd BOSS_BUTCHER        another battle id (stages.xml name)
rem    play_debug.cmd BOSS_LYNX arena     ... and a different location
rem
rem  `story` is the mode for "why did the story not continue / why no dialogs":
rem  it boots exactly like play.cmd (your save, Dojo first, map decides the
rem  opponent), only with the traces on. The `--fight` modes skip the map and the
rem  quest entry by design, so they can NEVER show a story dialog.
rem ============================================================================
setlocal
set "ROOT=%~dp0"
set "BATTLE=%~1"
if "%BATTLE%"=="" set "BATTLE=BOSS_LYNX"
set "LOC=%~2"
if "%LOC%"=="" set "LOC=bamboo_grove"
set "STORY="
if /i "%BATTLE%"=="story" set "STORY=1"
set "OUT=%ROOT%.harness\debug_logs\%DATE:~-4%%DATE:~3,2%%DATE:~0,2%_%TIME:~0,2%%TIME:~3,2%%TIME:~6,2%"
set "OUT=%OUT: =0%"
if not exist "%OUT%" mkdir "%OUT%"

rem --- model / pose / placement -------------------------------------------
set SF2_TRACE_ANCHOR=1
set SF2_TRACE_ALIGN=1
set SF2_TRACE_CAP=1
set SF2_TRACE_OFFSET=1
set SF2_TRACE_POS=1
set SF2_TRACE_STANCE=1
rem --- mesh / cloth -------------------------------------------------------
set SF2_TRACE_BADTRI=1
set SF2_TRACE_EDGES=1
set SF2_TRACE_CLOTHSPACE=1
set SF2_TRACE_CLOTH_FRAME=1
rem --- ragdoll ------------------------------------------------------------
set SF2_RD_SEED_PROBE=1
set SF2_RAGDOLL_VERBOSE=1
rem --- combat / hits / walls ----------------------------------------------
set SF2_TRACE_HITLOG=1
set SF2_TRACE_DMG=1
set SF2_TRACE_WALLS=1
set SF2_TRACE_WEAPON=1
set SF2_TRACE_CAM=1
rem [needed for the root-vs-mesh check] `[sepd] root=/dpiv=/drawn=` per frame, so a
rem gap between the drawn body and its root can be measured from this log. Without
rem it the "mesh sticks in the opponent" item cannot be verified on a player run.
set SF2_TRACE_SEP=1
rem [UI LOG] every drawn quad: frame, order, texture, screen rect, uv, tint.
rem Needed to compare a composite (the scroll rod caps, dialog paper) with the
rem original's atlas assembly - positions/sizes/uv of each piece, not eyeballing.
rem [bar log] every notification-bar text change (id + time): shows whether the
rem quest dialog repeats (tutorial_move -> tutorial_punchbag -> tutorial_move).
set SF2_TRACE_IB=1
set SF2_TRACE_UI=1
rem sample every 10th frame (a dialog stays up for many frames, so the
rem UI states are all captured without 190k lines per fight)
set SF2_TRACE_UI_EVERY=10
rem --- per-frame JSON state (the same rows the oracle diff uses) -----------
set SF2_DEBUG_LOG=1
rem --- [missiles] per-6-frame position of every thrown child, so "the missile is
rem     jerked across the location" can be measured (x must be monotonic).
set SF2_CHILD_TICK=1
rem --- [edge] the clip-hold arming decision for EVERY clip start, so a wall
rem     stick shows whether the hold armed and which term refused it.
set SF2_TRACE_CLIPHOLD=1
rem --- SILENT + LIGHT: no audio device, no decoded voices (the human's standing
rem     request: a debug run must not play sound and must use less RAM). Event
rem     counters keep working, so the `[audio] shutdown: total=N` census is intact.
rem     Comment this line out only when the defect is about sound itself.
set SF2_NO_AUDIO=1

echo.
if defined STORY goto story_intro
echo   Fight: %BATTLE%  location: %LOC%  -  full trace on
echo   Log folder: %OUT%
echo.
echo   Play the fight: hit the enemy, THROW him, push him into a wall,
echo   let him knock you down. Then CLOSE the window.
echo.
echo   WHAT TO DO - the three things that are still unverified:
echo     1. walk right INTO the enemy, and separately into the BAG
echo        - they must not slide with you, the mesh must not lag the bones
echo     2. land 2-3 KNOCKDOWNS - the hits that throw the body away
echo     3. jump off the LEFT wall and off the RIGHT wall
echo.
"%ROOT%build\app\game\Release\game.exe" "%ROOT%reference\www\res" "%ROOT%reference\saves\save.xml" --windowed --fight --battle %BATTLE% --zone ZONE_1 --fight-ordinal 0 --location %LOC% --dump-pose 6000 --dump-state 6000 > "%OUT%\fight_log.txt" 2>&1
goto after_run

:story_intro
echo   STORY mode: normal boot on YOUR save - Dojo, then the map decides the
echo   opponent. Play the next story battle, open the shop, take the quest
echo   dialogs. Then CLOSE the window.
echo   Log folder: %OUT%
echo.
"%ROOT%build\app\game\Release\game.exe" "%ROOT%reference\www\res" "%ROOT%reference\saves\save.xml" --windowed --dump-pose 6000 --dump-state 6000 > "%OUT%\fight_log.txt" 2>&1

:after_run

copy /y "%ROOT%reference\traces\native_pose.jsonl" "%OUT%\" >nul 2>&1
copy /y "%ROOT%reference\traces\native_state.jsonl" "%OUT%\" >nul 2>&1
copy /y "%ROOT%reference\traces\native_audio.jsonl" "%OUT%\" >nul 2>&1

rem --- first-pass analysis: did the fight capture any drawn-pose jumps? ----
if exist "%ROOT%reference\tools\pose_com_jumps.py" (
    python "%ROOT%reference\tools\pose_com_jumps.py" "%OUT%\fight_log.txt" > "%OUT%\summary.txt" 2>&1
    echo.
    type "%OUT%\summary.txt"
)

rem --- one file to send ----------------------------------------------------
for %%F in ("%OUT%") do set "OUTNAME=%%~nxF"
where tar >nul 2>&1 && tar -a -c -f "%OUT%.zip" -C "%ROOT%.harness\debug_logs" "%OUTNAME%" >nul 2>&1
if exist "%OUT%.zip" (
    echo.
    echo   Done. Send this file:  %OUT%.zip
) else (
    echo.
    echo   Done. Send this folder:  %OUT%
)
echo.
pause
