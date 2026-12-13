; DXR Splat Viewer — Windows Installer
; Copyright 2026, DisplayXR
; SPDX-License-Identifier: Apache-2.0
;
; Build: makensis /DVERSION=1.2.0 /DBIN_DIR=<demo-build-dir> /DSOURCE_DIR=<demo-repo-root> /DOUTPUT_DIR=<output-dir> DisplayXRGaussianSplatInstaller.nsi
;
; Hard-prereqs the DisplayXR runtime (HKLM\Software\DisplayXR\Runtime\InstallPath).
; Installs the demo exe + bundled scene to Program Files\DisplayXR\Demos\GaussianSplat\.
; Drops a registered-mode app manifest + icons under %ProgramData%\DisplayXR\apps\
; so the DisplayXR Shell launcher discovers the tile (system-wide, since the
; installer runs elevated). See docs/specs/displayxr-app-manifest.md.

!ifndef VERSION
    !define VERSION "1.0.0"
!endif
!ifndef VERSION_MAJOR
    !define VERSION_MAJOR "1"
!endif
!ifndef VERSION_MINOR
    !define VERSION_MINOR "0"
!endif
!ifndef VERSION_PATCH
    !define VERSION_PATCH "0"
!endif

!ifndef BIN_DIR
    !define BIN_DIR "${__FILEDIR__}\..\build\windows"
!endif
!ifndef SOURCE_DIR
    !define SOURCE_DIR "${__FILEDIR__}\.."
!endif
!ifndef OUTPUT_DIR
    !define OUTPUT_DIR "${__FILEDIR__}"
!endif

;--------------------------------
; Code signing (SIGN_CMD passed from build-installer.bat; empty/absent =
; unsigned build). SIGN_CMD carries no secret — on a signing-capable build
; machine it points at the configured signer; elsewhere it is absent and the
; build is unsigned.
;
; The installer .exe is signed via !finalize. The UNINSTALLER is signed via a
; two-pass build instead of !uninstfinalize (which is unreliable — the
; uninstaller NSIS writes at install time inherits the signed installer's
; cert-table pointer, which can dangle past the smaller uninstaller file =>
; effectively unsigned): compile an INNER installer whose only job is to
; WriteUninstaller to %TEMP% and Quit; run it; sign that %TEMP%\Uninstall.exe;
; then File-include the pre-signed uninstaller in the real pass. INNER is
; RequestExecutionLevel user so it never triggers UAC from makensis.
!ifndef INNER
    !ifdef SIGN_CMD
        !if "${SIGN_CMD}" != ""
            !finalize '${SIGN_CMD} "%1"'
            !makensis '-DINNER "-DVERSION=${VERSION}" "-DVERSION_MAJOR=${VERSION_MAJOR}" "-DVERSION_MINOR=${VERSION_MINOR}" "-DVERSION_PATCH=${VERSION_PATCH}" "-DSOURCE_DIR=${SOURCE_DIR}" "-DBIN_DIR=${BIN_DIR}" "-DOUTPUT_DIR=${OUTPUT_DIR}" "${__FILE__}"' = 0
            !system '"$%TEMP%\DisplayXRGaussianSplatSetup_inner.exe"' = 2
            !system '${SIGN_CMD} "$%TEMP%\Uninstall.exe"' = 0
            !define USE_PRESIGNED_UNINST
        !endif
    !endif
!endif

;--------------------------------
; General

Name "DXR Splat Viewer ${VERSION}"
!ifdef INNER
    ; Throwaway inner installer: only emits the uninstaller to %TEMP%.
    OutFile "$%TEMP%\DisplayXRGaussianSplatSetup_inner.exe"
    RequestExecutionLevel user
!else
    OutFile "${OUTPUT_DIR}\DisplayXRGaussianSplatSetup-${VERSION}.exe"
    RequestExecutionLevel admin
!endif
InstallDir "$PROGRAMFILES64\DisplayXR\Demos\GaussianSplat"
InstallDirRegKey HKLM "Software\DisplayXR\Demos\GaussianSplat" "InstallPath"
ShowInstDetails show
ShowUninstDetails show

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "WordFunc.nsh"
!insertmacro VersionCompare

;--------------------------------
; Abort a pre-flight check without ever showing a modal in silent mode.
;
; NSIS does NOT suppress MessageBox under /S — it shows and blocks forever.
; The DisplayXR meta-bundle runs every child installer as
; `ExecWait '<child> /S'` and aborts the chain on a non-zero exit, so a modal
; here would hang the ENTIRE bundle against a window nobody can see. In silent
; mode set a distinct exit code instead; the bundle already surfaces that as
; "<component> installer exited with code $0. Aborting bundle."
;
; Codes: 3 = not 64-bit, 4 = runtime absent, 5 = runtime below the floor.
; (2 is reserved — the INNER uninstaller-emitting pass exits 2 by design.)
!macro AbortWithReason CODE MSG
    ${If} ${Silent}
        SetErrorLevel ${CODE}
    ${Else}
        MessageBox MB_ICONSTOP "${MSG}"
    ${EndIf}
    Abort
!macroend

; Older releases installed the launcher icons as icon.png / icon_sbs.png in
; the shared %ProgramData%\DisplayXR\apps\. remove_legacy_icons.ps1 deletes
; one only if its hash matches an icon this demo shipped AND no other app's
; manifest references it; otherwise it is left in place.
!macro RemoveLegacyIcons
    InitPluginsDir
    File "/oname=$PLUGINSDIR\remove_legacy_icons.ps1" "${SOURCE_DIR}\installer\remove_legacy_icons.ps1"
    nsExec::ExecToLog 'powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\remove_legacy_icons.ps1" -AppsDir "$APPDATA\DisplayXR\apps" -OwnManifest gaussian_splatting.displayxr.json'
    Pop $1
!macroend

; Minimum runtime version. Bumped to 1.3.0 with the Ctrl+T transparent-bg
; toggle: the demo now creates the HWND with WS_EX_NOREDIRECTIONBITMAP and the
; session with transparentBackgroundEnabled=XR_TRUE unconditionally, which
; only render correctly against runtime ≥ 1.3.0's VK→D3D11 KMT-shared-texture
; / DComp bridge (PR #215). Older runtimes produce a broken/black window.
!define MIN_RUNTIME_VERSION "1.3.0"

;--------------------------------
; UI

!define MUI_ABORTWARNING

; Installer / wizard / uninstaller icon + wizard artwork — DisplayXR icon v3.
!define MUI_ICON   "${SOURCE_DIR}\windows\displayxr\icon.ico"
!define MUI_UNICON "${SOURCE_DIR}\windows\displayxr\icon_uninstall.ico"
!define MUI_HEADERIMAGE
!define MUI_HEADERIMAGE_RIGHT
!define MUI_HEADERIMAGE_BITMAP "${SOURCE_DIR}\installer\assets\nsis_header.bmp"
!define MUI_WELCOMEFINISHPAGE_BITMAP   "${SOURCE_DIR}\installer\assets\nsis_welcome.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${SOURCE_DIR}\installer\assets\nsis_welcome.bmp"
!define MUI_WELCOMEPAGE_TITLE "DXR Splat Viewer Setup"
!define MUI_WELCOMEPAGE_TEXT "This will install DXR Splat Viewer for the DisplayXR runtime.$\r$\n$\r$\nThe DisplayXR runtime must be installed first."

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

;--------------------------------
; Pre-flight: hard-prereq the runtime

Function .onInit
!ifdef INNER
    ; Inner pass only: emit the uninstaller to %TEMP% (the binary that gets
    ; signed and File-included by the real pass) then bail — no UI, no install.
    ; This whole path is absent from the real installer.
    SetSilent silent
    WriteUninstaller "$%TEMP%\Uninstall.exe"
    Quit
!endif
    ${IfNot} ${RunningX64}
        !insertmacro AbortWithReason 3 "DisplayXR requires 64-bit Windows."
    ${EndIf}

    ; HKLM\Software\DisplayXR\Runtime\InstallPath is set by the runtime
    ; installer's "DisplayXR Runtime" section. NSIS is a 32-bit executable so
    ; HKLM access is silently redirected through WOW6432Node by default; the
    ; runtime writes to the 64-bit view. Switch to 64-bit view to match.
    SetRegView 64
    ReadRegStr $0 HKLM "Software\DisplayXR\Runtime" "InstallPath"
    ReadRegStr $1 HKLM "Software\DisplayXR\Runtime" "Version"
    SetRegView 32
    ${If} $0 == ""
        !insertmacro AbortWithReason 4 "DisplayXR runtime is not installed.$\r$\n$\r$\nInstall the DisplayXR runtime first, then re-run this installer.$\r$\n$\r$\nGet it from:$\r$\nhttps://github.com/DisplayXR/displayxr-runtime/releases"
    ${EndIf}

    ; Enforce the minimum runtime version for the Vulkan transparent-window
    ; bridge (PR #215) this demo relies on. The Leia SR Vulkan weaver DLL is
    ; the Leia plug-in's concern (it ships + loads SimulatedRealityVulkanBeta.dll
    ; itself) — the demo neither bundles nor depends on it being on PATH.
    ${VersionCompare} "$1" "${MIN_RUNTIME_VERSION}" $2
    ${If} $2 == 2
        !insertmacro AbortWithReason 5 "DisplayXR runtime $1 is too old.$\r$\n$\r$\nThis demo requires runtime ${MIN_RUNTIME_VERSION} or later.$\r$\n$\r$\nUpdate from:$\r$\nhttps://github.com/DisplayXR/displayxr-runtime/releases"
    ${EndIf}
FunctionEnd

;--------------------------------
; Install

Section "DXR Splat Viewer" SecDemo
    SectionIn RO

    ; Match the runtime installer's 64-bit registry view so HKLM keys land
    ; in the canonical (non-WOW6432Node) hive.
    SetRegView 64

    ; All-users context — $APPDATA -> %ProgramData%, $SMPROGRAMS -> All Users.
    SetShellVarContext all

    ; Kill any running instance so we can overwrite the exe.
    nsExec::ExecToLog 'taskkill /f /im gaussian_splatting_handle_vk_win.exe'
    Pop $0

    SetOutPath "$INSTDIR"
    File "${BIN_DIR}\gaussian_splatting_handle_vk_win.exe"
    File "${BIN_DIR}\butterfly.spz"
    ; The Library's other samples: fetched at build time (assets/remote_samples.json) and
    ; copied next to the exe by gs_copy_browser_samples. Named one by one, so a build that
    ; lacks one fails here instead of installing a Library with a missing file.
    File "${BIN_DIR}\kaws_family.spz"
    File "${BIN_DIR}\venus_de_milo.sog"
    File "${BIN_DIR}\zafra_castle.sog"
    File "${BIN_DIR}\stonehenge.sog"
    ; The in-app Library's sample thumbnails (thumbs/<stem>_2x1.png), staged next
    ; to the exe by gs_copy_browser_samples (3dgs_common/browser/browser.cmake).
    SetOutPath "$INSTDIR\thumbs"
    File "${BIN_DIR}\thumbs\*.png"
    SetOutPath "$INSTDIR"

    ; OpenXR loader — an OpenXR app must carry its own openxr_loader.dll next
    ; to the exe. The runtime ships a copy in its install dir, but that dir is
    ; intentionally not on PATH and is not part of an app's DLL search order
    ; (app exe dir → System32 → cwd → PATH), so a demo installed under
    ; Demos\GaussianSplat\ can't find it there. Without this the demo fails to
    ; launch with "openxr_loader.dll not found". The Windows build stages it
    ; next to the exe (windows/CMakeLists.txt POST_BUILD + the CI loader-stage
    ; step), mirroring the macOS bundle which already ships libopenxr_loader.
    File "${BIN_DIR}\openxr_loader.dll"

    ; Drop the registered-mode app manifest + icons under %ProgramData%
    ; (system-wide, installer-elevated — matches §2.2 of the manifest spec).
    ; The shell launcher scans %ProgramData%\DisplayXR\apps\ on every workspace
    ; activate and picks up the tile.
    CreateDirectory "$APPDATA\DisplayXR\apps"
    SetOutPath "$APPDATA\DisplayXR\apps"

    ; Manifest + icons live together; icon paths inside the manifest are
    ; resolved relative to the manifest file (per spec §2.3). Per-app icon
    ; names — the apps dir is shared by every registered DisplayXR app, so a
    ; generic icon.png / icon_sbs.png collides with another app's.
    File "${SOURCE_DIR}\windows\displayxr\gaussian_splatting_icon.png"
    File "${SOURCE_DIR}\windows\displayxr\gaussian_splatting_icon_sbs.png"

    ; Generate the manifest with an absolute exe_path pointing at the
    ; install dir we just populated. We can't reuse the in-tree sidecar
    ; (which omits exe_path) because that's sidecar-mode; here we need
    ; registered-mode.
    FileOpen $0 "$APPDATA\DisplayXR\apps\gaussian_splatting.displayxr.json" w
    FileWrite $0 '{$\r$\n'
    FileWrite $0 '  "schema_version": 1,$\r$\n'
    FileWrite $0 '  "name": "Splat Viewer",$\r$\n'
    FileWrite $0 '  "type": "3d",$\r$\n'
    FileWrite $0 '  "category": "demo",$\r$\n'
    FileWrite $0 '  "display_mode": "auto",$\r$\n'
    FileWrite $0 '  "description": "Interactive viewer for 3D Gaussian Splatting scenes (.spz / .ply). Drag-and-drop a scene, or press Ctrl+O for the Library. Bundled with five sample scenes.",$\r$\n'
    FileWrite $0 '  "icon": "gaussian_splatting_icon.png",$\r$\n'
    FileWrite $0 '  "icon_3d": "gaussian_splatting_icon_sbs.png",$\r$\n'
    FileWrite $0 '  "icon_3d_layout": "sbs-lr",$\r$\n'
    ; Use forward slashes in exe_path so the JSON parses with any strict
    ; library — the manifest spec accepts either separator and normalizes.
    ${WordReplace} "$INSTDIR" "\" "/" "+" $1
    FileWrite $0 '  "exe_path": "$1/gaussian_splatting_handle_vk_win.exe"$\r$\n'
    FileWrite $0 '}$\r$\n'
    FileClose $0

    ; Upgrade from a release that installed the generic icon.png /
    ; icon_sbs.png: remove them, but only when they are provably this demo's
    ; (SHA-256 of an icon we shipped) and no other app's manifest uses them.
    !insertmacro RemoveLegacyIcons

    ; Registry breadcrumbs.
    SetRegView 64
    WriteRegStr HKLM "Software\DisplayXR\Demos\GaussianSplat" "InstallPath" "$INSTDIR"
    WriteRegStr HKLM "Software\DisplayXR\Demos\GaussianSplat" "Version" "${VERSION}"

    ; Add/Remove Programs entry.
    ; In a signed build, install the pre-signed uninstaller produced by the
    ; inner pass (two-pass signing — see the code-signing block in the header);
    ; otherwise (unsigned build / CI) write it normally. File /oname respects
    ; the current $OUTDIR (set to $APPDATA\DisplayXR\apps above), so point it
    ; back at $INSTDIR where the UninstallString entries below expect it.
!ifdef USE_PRESIGNED_UNINST
    SetOutPath "$INSTDIR"
    File "/oname=Uninstall.exe" "$%TEMP%\Uninstall.exe"
!else
    WriteUninstaller "$INSTDIR\Uninstall.exe"
!endif
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "DisplayName" "DXR Splat Viewer"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "DisplayIcon" "$INSTDIR\gaussian_splatting_handle_vk_win.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "Publisher" "DisplayXR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "DisplayVersion" "${VERSION}"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "VersionMajor" ${VERSION_MAJOR}
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "VersionMinor" ${VERSION_MINOR}
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "NoRepair" 1
    ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
    IntFmt $0 "0x%08X" $0
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat" \
        "EstimatedSize" "$0"
SectionEnd

Section "Shortcuts" SecShortcut
    SetShellVarContext all
    ; Shortcut working dir = $OUTPATH at CreateShortCut time; pin it to the
    ; install dir so the Start-menu and desktop shortcuts match.
    SetOutPath "$INSTDIR"
    ; Pre-rename name (before "DXR Splat Viewer"): an upgrade would otherwise leave
    ; the old .lnk behind next to the new one.
    Delete "$SMPROGRAMS\DisplayXR\Gaussian Splat Viewer.lnk"
    Delete "$DESKTOP\Gaussian Splat Viewer.lnk"
    CreateDirectory "$SMPROGRAMS\DisplayXR"
    CreateShortCut "$SMPROGRAMS\DisplayXR\DXR Splat Viewer.lnk" \
        "$INSTDIR\gaussian_splatting_handle_vk_win.exe" "" \
        "$INSTDIR\gaussian_splatting_handle_vk_win.exe" 0
    ; Desktop shortcut. All-users context, so it lands on the Public desktop
    ; (matches the HKLM install and the all-users Start-menu entry).
    CreateShortCut "$DESKTOP\DXR Splat Viewer.lnk" \
        "$INSTDIR\gaussian_splatting_handle_vk_win.exe" "" \
        "$INSTDIR\gaussian_splatting_handle_vk_win.exe" 0
SectionEnd

;--------------------------------
; Uninstall

Section "Uninstall"
    SetRegView 64
    SetShellVarContext all

    nsExec::ExecToLog 'taskkill /f /im gaussian_splatting_handle_vk_win.exe'
    Pop $0

    ; The DisplayXR Shell periodically scans %ProgramData%\DisplayXR\apps\
    ; and may hold an open handle to gaussian_splatting.displayxr.json, which
    ; makes the Delete below silently fail (issue #10). Kill it first; the
    ; user re-invokes the shell to get it back. Sleep 500 gives Windows a
    ; moment to release the handle.
    DetailPrint "Stopping DisplayXR Shell to release manifest handles..."
    nsExec::ExecToLog 'taskkill /f /im displayxr-shell.exe'
    Pop $0
    Sleep 500

    ; Remove the registered-mode manifest + icons.
    ; /REBOOTOK schedules deletion on next reboot if the file is still locked
    ; at uninstall time (belt-and-suspenders on top of the taskkill above).
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\gaussian_splatting.displayxr.json"
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\gaussian_splatting_icon.png"
    Delete /REBOOTOK "$APPDATA\DisplayXR\apps\gaussian_splatting_icon_sbs.png"
    ; Generic names left by an older release (normally already removed by
    ; the upgrade). Same ownership rule as the installer — never by name alone.
    !insertmacro RemoveLegacyIcons
    RMDir "$APPDATA\DisplayXR\apps"

    ; Remove install dir contents.
    Delete "$INSTDIR\gaussian_splatting_handle_vk_win.exe"
    Delete "$INSTDIR\butterfly.spz"
    Delete "$INSTDIR\kaws_family.spz"
    Delete "$INSTDIR\venus_de_milo.sog"
    Delete "$INSTDIR\zafra_castle.sog"
    Delete "$INSTDIR\stonehenge.sog"
    Delete "$INSTDIR\thumbs\*.png"
    RMDir "$INSTDIR\thumbs"
    Delete "$INSTDIR\openxr_loader.dll"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    RMDir "$PROGRAMFILES64\DisplayXR\Demos"

    ; Start-menu + desktop shortcuts (current name and the pre-rename name).
    Delete "$SMPROGRAMS\DisplayXR\DXR Splat Viewer.lnk"
    Delete "$SMPROGRAMS\DisplayXR\Gaussian Splat Viewer.lnk"
    Delete "$DESKTOP\DXR Splat Viewer.lnk"
    Delete "$DESKTOP\Gaussian Splat Viewer.lnk"
    ; Don't RMDir $SMPROGRAMS\DisplayXR — the runtime's own shortcuts may
    ; still live there.

    ; The displayxr-view: protocol association (the "undock" launch contract).
    ; It is written by the VIEWER at launch, not here — this installer runs
    ; elevated, so an HKCU write would land in the elevating admin's hive rather
    ; than the logged-in user's. So there is nothing to install; there is only
    ; something to clean up, and ONLY if this viewer still owns it.
    ;
    ; Every DisplayXR viewer registers the same scheme, last writer wins. If the
    ; model viewer (or any sibling) owns it now, deleting the key would break a
    ; product the user did NOT uninstall. Hence the guard: delete only while the
    ; registered command still points inside $INSTDIR.
    ; The viewer writes exactly one command form (view_protocol.h CommandFor:
    ; `"<exe>" "%1"`), so an equality test IS the "still points into $INSTDIR"
    ; check, and it cannot misfire on a sibling whose path merely contains a
    ; similar substring. NSIS `==` is case-insensitive, so path casing is fine.
    ;
    ; Best-effort by nature: an uninstaller elevated by a DIFFERENT user reads
    ; that admin's HKCU, not the logged-in user's. Leaving the key behind is
    ; harmless — EnsureViewProtocolRegistered rewrites any association whose
    ; command names an executable that no longer exists.
    ReadRegStr $0 HKCU "Software\Classes\displayxr-view\shell\open\command" ""
    StrCpy $1 '"$INSTDIR\gaussian_splatting_handle_vk_win.exe" "%1"'
    ${If} $0 == $1
        DetailPrint "Removing displayxr-view protocol association (owned by this viewer)"
        DeleteRegKey HKCU "Software\Classes\displayxr-view"
    ${ElseIf} $0 != ""
        DetailPrint "Leaving displayxr-view protocol association alone (owned by another viewer)"
    ${EndIf}

    DeleteRegKey HKLM "Software\DisplayXR\Demos\GaussianSplat"
    DeleteRegKey /ifempty HKLM "Software\DisplayXR\Demos"
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\DisplayXRGaussianSplat"
SectionEnd

;--------------------------------
; Version metadata

VIProductVersion "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_PATCH}.0"
VIAddVersionKey "ProductName" "DXR Splat Viewer"
VIAddVersionKey "CompanyName" "DisplayXR"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 DisplayXR"
VIAddVersionKey "FileDescription" "DXR Splat Viewer Installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
