; Set search path
!addincludedir "${__FILEDIR__}"

; Installer initial constants
!define PRODUCT_NAME "6glive desk"
!define PRODUCT_VERSION "${VERSION}"
!define PRODUCT_VERSION_NUMERIC "${VERSION_NUMERIC}"
!define PRODUCT_PUBLISHER "6gliveDesk"
!define PRODUCT_WEB_SITE "https://desk.6glive.com/"
!define APP_NAME "6gliveDesk"
!define UNINSTALL_REG_KEY "CrossDesk"
!define PRODUCT_SERVICE_NAME "CrossDeskService"

; Installer icon path
!define MUI_ICON "${__FILEDIR__}\..\..\resources\windows\crossdesk.ico"

; Compression settings
SetCompressor /FINAL lzma

; Request admin privileges (needed to write HKLM)
RequestExecutionLevel admin

; ------ MUI Modern UI Definition ------
!include "MUI.nsh"
!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES

; Add run-after-install option
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "Run ${PRODUCT_NAME}"
!define MUI_FINISHPAGE_RUN_FUNCTION LaunchApp

!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_RESERVEFILE_INSTALLOPTIONS
; ------ End of MUI Definition ------

; Include LogicLib for process handling
!include "LogicLib.nsh"
!include "FileFunc.nsh"
; Local builds: nsProcess.dll ships inside apps/desktop/scripts/windows, so no
; copy into the NSIS Program Files directory is required.
!addplugindir /x86-unicode "${__FILEDIR__}"
Var UpdateMode

Function .onInit
    ${GetParameters} $0
    ClearErrors
    ${GetOptions} $0 "/CROSSDESK_UPDATE" $1
    StrCpy $UpdateMode 0
    ${IfNot} ${Errors}
        StrCpy $UpdateMode 1
    ${EndIf}
FunctionEnd

Name "${PRODUCT_NAME} ${PRODUCT_VERSION}"
OutFile "6glive-desk-win-x64-v${PRODUCT_VERSION}.exe"
VIProductVersion "${PRODUCT_VERSION_NUMERIC}"
VIAddVersionKey /LANG=2052 "CompanyName" "6gliveDesk"
VIAddVersionKey /LANG=2052 "FileDescription" "6gliveDesk Installer"
VIAddVersionKey /LANG=2052 "FileVersion" "${PRODUCT_VERSION}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "Copyright (C) 6gliveDesk"
VIAddVersionKey /LANG=2052 "OriginalFilename" "crossdesk-win-x64-${PRODUCT_VERSION}.exe"
VIAddVersionKey /LANG=2052 "ProductName" "${PRODUCT_NAME}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${PRODUCT_VERSION}"
InstallDir "$PROGRAMFILES64\6glive desk"
InstallDirRegKey HKCU "Software\${PRODUCT_NAME}" "InstallDir"
ShowInstDetails show

Section "MainSection"
    ; The updater has already coordinated shutdown. Never kill unrelated
    ; instances by name during an unattended upgrade.
    ${If} $UpdateMode = 1
        Goto installApp
    ${EndIf}
    ; Check if 6gliveDesk is running
    StrCpy $1 "6glive-desk.exe"
    
    ; 覆盖安装必须先结束客户端：slint_cpp.dll 等 DLL 被运行中的进程加载时无法覆盖。
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0
        MessageBox MB_ICONQUESTION|MB_YESNO|MB_DEFBUTTON2 \
            "检测到 6glive desk 正在运行。$\r$\n$\r$\n继续安装会立即结束客户端，并中断当前远程会话（约 1-2 分钟）。$\r$\n无人值守机器建议在客户端里使用「检查更新」，它会在会话结束后自动安装。$\r$\n$\r$\n仍要继续安装吗？" \
            IDYES installApp IDNO cancelInstall
    ${EndIf}
    Goto installApp

cancelInstall:
    SetDetailsPrint both
    MessageBox MB_ICONEXCLAMATION|MB_OK "安装已取消，客户端和远程会话均未受影响。"
    Abort

installApp:
    Call StopInstalledService

    SetOutPath "$INSTDIR"
    ; The signed release determines file versions, not filesystem timestamps.
    SetOverwrite on

    ; Main application executable path
    File /oname=6glive-desk.exe "..\..\..\..\build\windows\x64\release\6glive-desk.exe"
    File "..\..\..\..\build\windows\x64\release\crossdesk_updater.exe"
    ; Bundle service-side binaries required by the Windows service flow
    File "..\..\..\..\build\windows\x64\release\crossdesk_service.exe"
    File "..\..\..\..\build\windows\x64\release\crossdesk_session_helper.exe"
    File "..\..\..\..\build\windows\x64\release\crossdesk_privacy_cursor_helper.exe"
    File "..\..\..\..\build\windows\x64\release\crossdesk_privacy_window.dll"
    ; Require the Slint runtime so an incomplete build cannot be packaged.
    File "..\..\..\..\build\windows\x64\release\slint_cpp.dll"
    ; Bundle the remaining runtime DLLs from the release output directory
    File /x crossdesk_privacy_window.dll /x slint_cpp.dll "..\..\..\..\build\windows\x64\release\*.dll"
    ; Amyuni usbmmidd_v2 virtual display driver for headless hosts. xmake
    ; copies apps\desktop\resources\windows\usbmmidd_v2 into the release
    ; output directory after building crossdesk; its License.txt ships with it.
    File /r "..\..\..\..\build\windows\x64\release\usbmmidd_v2"

    ; 兜底：万一安装过程中又被拉起一个旧实例，这里再清一次。
    nsExec::ExecToLog 'taskkill /F /IM 6glive-desk.exe'
    Pop $0
    Delete "$INSTDIR\6glive-desk.exe.old"

    Call RegisterInstalledService

    ; Import the previous user's startup preference after installing service
    ; binaries. The migration CLI also runs during a silent updater install.
    ClearErrors
    ExecWait '"$INSTDIR\6glive-desk.exe" --autostart-migrate' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        DetailPrint "6gliveDesk will retry auto-start migration on the next launch."
        IfSilent +2
        MessageBox MB_ICONEXCLAMATION|MB_OK "6gliveDesk will retry auto-start migration when you next open it."
    ${EndIf}

    ; Write uninstall information
    WriteUninstaller "$INSTDIR\uninstall.exe"

    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayName" "${PRODUCT_NAME}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "Publisher" "${PRODUCT_PUBLISHER}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "URLInfoAbout" "${PRODUCT_WEB_SITE}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\6glive-desk.exe"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoRepair" 1
    WriteRegStr HKCU "Software\${PRODUCT_NAME}" "InstallDir" "$INSTDIR"
    Call LaunchClientAfterSilentInstall
SectionEnd

Section -AdditionalIcons
    ; Desktop shortcut
    CreateShortCut "$DESKTOP\${PRODUCT_NAME}.lnk" "$INSTDIR\6glive-desk.exe" "" "$INSTDIR\6glive-desk.exe"

    ; Start menu shortcut
    CreateShortCut "$SMPROGRAMS\${PRODUCT_NAME}.lnk" "$INSTDIR\6glive-desk.exe" "" "$INSTDIR\6glive-desk.exe"
SectionEnd

Section "Uninstall"
    ; Check if 6gliveDesk is running
    StrCpy $1 "6glive-desk.exe"
    
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0
        MessageBox MB_ICONQUESTION|MB_YESNO "6gliveDesk is running. Do you want to close it and uninstall?" IDYES closeApp IDNO cancelUninstall
    ${Else}
        Goto uninstallApp
    ${EndIf}

closeApp:
    nsProcess::_KillProcess "$1"
    Pop $R0
    Sleep 500
    Goto uninstallApp

cancelUninstall:
    SetDetailsPrint both
    MessageBox MB_ICONEXCLAMATION|MB_OK "Uninstallation has been aborted."
    Abort

uninstallApp:
    ClearErrors
    ExecWait '"$INSTDIR\6glive-desk.exe" --autostart-uninstall' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        MessageBox MB_ICONEXCLAMATION|MB_OK "Could not remove 6gliveDesk auto-start. Remove any remaining 6gliveDesk Autostart tasks in Task Scheduler."
    ${EndIf}
    Call un.UnregisterInstalledService
    SetShellVarContext all
    IfFileExists "$APPDATA\CrossDeskUnattended" 0 keepMachineProfile
    MessageBox MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2 "Delete the machine device ID, saved password and trusted devices? Choose No to keep them for reinstallation." /SD IDNO IDNO keepMachineProfile
    ClearErrors
    ExecWait '"$INSTDIR\CrossDesk.exe" --purge-unattended-profile' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        MessageBox MB_ICONSTOP|MB_OK "Could not delete the machine profile. Close all CrossDesk processes and retry the uninstall."
        Abort
    ${EndIf}
keepMachineProfile:
    SetShellVarContext current
    Call un.RemoveUsbmmiddDriver

    ; Delete main executable and uninstaller
    Delete "$INSTDIR\6glive-desk.exe"
    Delete "$INSTDIR\6glive-desk.exe.old"
    Delete "$INSTDIR\crossdesk_updater.exe"
    Delete "$INSTDIR\crossdesk_service.exe"
    Delete "$INSTDIR\crossdesk_session_helper.exe"
    Delete "$INSTDIR\crossdesk_privacy_cursor_helper.exe"
    Delete "$INSTDIR\crossdesk_privacy_window.dll"
    Delete "$INSTDIR\uninstall.exe"

    ; Leave the install directory before removing it
    SetOutPath "$TEMP"

    ; Recursively delete installation directory
    RMDir /r "$INSTDIR"

    ; Delete desktop and start menu shortcuts
    Delete "$DESKTOP\${PRODUCT_NAME}.lnk"
    Delete "$SMPROGRAMS\${PRODUCT_NAME}.lnk"

    ; Delete registry uninstall entry
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}"

    ; Delete remembered install dir
    DeleteRegKey HKCU "Software\${PRODUCT_NAME}"

    ; Recursively delete CrossDesk folder in user AppData
    RMDir /r "$APPDATA\CrossDesk"
    RMDir /r "$LOCALAPPDATA\CrossDesk"
SectionEnd

; ------ Functions ------
Function LaunchApp
    ${If} $UpdateMode = 1
        Return
    ${EndIf}
    Exec "$INSTDIR\6glive-desk.exe"
FunctionEnd

Function .onInstFailed
    SetErrorLevel 1
FunctionEnd

Function StopInstalledService
    IfFileExists "$INSTDIR\6glive-desk.exe" 0 stop_with_sc
    IfFileExists "$INSTDIR\crossdesk_service.exe" 0 stop_with_sc

    DetailPrint "Stopping existing 6gliveDesk service"
    ExecWait '"$INSTDIR\6glive-desk.exe" --service-stop' $0
    ${If} $0 = 0
        Call StopLeftoverProcesses
        Return
    ${EndIf}

stop_with_sc:
    DetailPrint "Stopping existing 6gliveDesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the existing 6gliveDesk service. The installation will be aborted."
        Abort
    ${EndIf}
    Sleep 1500
    Call StopLeftoverProcesses
FunctionEnd

; NTFS lets the installer replace a mapped executable, but any process that is
; still running keeps the OLD image in memory. On 2026-11-28 an upgrade left the
; SYSTEM unattended host running the previous build next to the new GUI, which
; produced duplicate signaling logins and a "new GUI + old host" mismatch.
; Stop both the SYSTEM host and any user GUI before copying files.
Function StopLeftoverProcesses
    ; 覆盖安装前必须结束所有加载了程序目录 DLL 的进程，否则会报
    ; "无法打开要写入的文件 ...\slint_cpp.dll"。
    DetailPrint "Closing leftover 6glive desk processes"
    nsExec::ExecToLog 'taskkill /F /FI "USERNAME eq NT AUTHORITY\SYSTEM" /IM 6glive-desk.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /FI "USERNAME eq NT AUTHORITY\SYSTEM" /IM crossdesk_session_helper.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /IM crossdesk_session_helper.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /IM crossdesk_privacy_cursor_helper.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /IM crossdesk_updater.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /IM 6glive-desk.exe'
    Pop $0
    ; 上一次"改名安装"可能留下 .old，先清掉，避免旧进程被再次拉起。
    Delete "$INSTDIR\6glive-desk.exe.old"
    Sleep 1200
    ClearErrors
FunctionEnd

Function RegisterInstalledService
    IfFileExists "$INSTDIR\6glive-desk.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\crossdesk_service.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\crossdesk_session_helper.exe" 0 missing_service_binary

    DetailPrint "Registering 6gliveDesk service"
    ExecWait '"$INSTDIR\6glive-desk.exe" --service-install' $0
    ${If} $0 != 0
        MessageBox MB_ICONSTOP|MB_OK "Failed to register the 6gliveDesk service. The installation will be aborted."
        Abort
    ${EndIf}

    ; Preserve an existing unattended opt-in and resume it after upgrades.
    ; A fresh install still registers the ordinary on-demand lock-screen service.
    SetRegView 64
    ReadRegDWORD $1 HKLM "Software\CrossDesk\Unattended" "Enabled"
    SetRegView 32
    ${If} $1 = 1
        ExecWait '"$INSTDIR\6glive-desk.exe" --service-start' $0
        ${If} $0 != 0
            MessageBox MB_ICONEXCLAMATION|MB_OK "Could not restart the unattended host. Run 6glive-desk.exe --service-start from an administrator terminal."
        ${EndIf}
    ${EndIf}
    DetailPrint "6gliveDesk service registered"

    Return

missing_service_binary:
    MessageBox MB_ICONSTOP|MB_OK "6gliveDesk service files are missing from the installer package. The installation will be aborted."
    Abort
FunctionEnd

Function un.UnregisterInstalledService
    ; Also disarm unattended startup when removal must fall back to sc.exe.
    SetRegView 64
    DeleteRegKey HKLM "Software\CrossDesk\Unattended"
    SetRegView 32
    IfFileExists "$INSTDIR\6glive-desk.exe" 0 unregister_with_sc

    DetailPrint "Stopping 6gliveDesk service"
    ExecWait '"$INSTDIR\6glive-desk.exe" --service-stop' $0
    ${If} $0 = 0
        DetailPrint "Removing 6gliveDesk service"
        ExecWait '"$INSTDIR\6glive-desk.exe" --service-uninstall' $0
        ${If} $0 = 0
            Return
        ${EndIf}
    ${EndIf}

unregister_with_sc:
    DetailPrint "Removing 6gliveDesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the 6gliveDesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
    Sleep 1500

    ExecWait '"$SYSDIR\sc.exe" delete ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
        MessageBox MB_ICONSTOP|MB_OK "Failed to remove the 6gliveDesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
FunctionEnd

; The session helper (or an elevated CrossDesk) installs the bundled usbmmidd
; driver on first headless use and records HKLM\SOFTWARE\CrossDesk\
; UsbmmiddDriverInstalled in the 64-bit registry view. Only a driver CrossDesk
; installed is removed here; one set up by the user for other software stays.
; deviceinstaller64.exe resolves usbmmIdd.dll relative to the working
; directory, so run it from the driver folder. Failures are logged, not fatal:
; the driver can still be removed from Device Manager.
Function un.RemoveUsbmmiddDriver
    IfFileExists "$INSTDIR\usbmmidd_v2\deviceinstaller64.exe" 0 done

    SetRegView 64
    ClearErrors
    ReadRegDWORD $0 HKLM "Software\${PRODUCT_NAME}" "UsbmmiddDriverInstalled"
    ${If} ${Errors}
    ${OrIf} $0 != 1
        SetRegView lastused
        Return
    ${EndIf}

    DetailPrint "Removing the usbmmidd virtual display driver installed by CrossDesk"
    SetOutPath "$INSTDIR\usbmmidd_v2"
    ; Unplug every virtual monitor first (the driver allows up to four).
    StrCpy $1 0
unplug_loop:
    nsExec::ExecToLog '"$INSTDIR\usbmmidd_v2\deviceinstaller64.exe" enableidd 0'
    Pop $2
    IntOp $1 $1 + 1
    ${If} $2 = 0
    ${AndIf} $1 < 4
        Goto unplug_loop
    ${EndIf}
    nsExec::ExecToLog '"$INSTDIR\usbmmidd_v2\deviceinstaller64.exe" stop usbmmidd'
    Pop $2
    nsExec::ExecToLog '"$INSTDIR\usbmmidd_v2\deviceinstaller64.exe" remove usbmmidd'
    Pop $2
    ${If} $2 != 0
        DetailPrint "usbmmidd driver removal returned $2; remove 'USB Mobile Monitor Virtual Display' from Device Manager if it remains"
    ${EndIf}
    SetOutPath "$TEMP"

    DeleteRegValue HKLM "Software\${PRODUCT_NAME}" "UsbmmiddDriverInstalled"
    DeleteRegKey /ifempty HKLM "Software\${PRODUCT_NAME}"
    SetRegView lastused

done:
FunctionEnd

; 自动更新走静默安装（/S）。更新助手在部分机器上拿不到交互桌面令牌，
; 表现就是"装完了没有任何窗口"。这里用任务计划以当前交互用户身份把客户端
; 拉起来：创建 → 立即运行 → 删除。非静默安装由完成页的"运行"复选框负责。
Function LaunchClientAfterSilentInstall
    IfSilent 0 done
    ReadEnvStr $1 USERNAME
    nsExec::ExecToLog 'schtasks /Create /TN 6gliveDeskPostUpdate /TR $\"$INSTDIR\6glive-desk.exe$\" /SC ONCE /ST 23:59 /RU $1 /IT /F'
    Pop $0
    DetailPrint "Post-update launch: create task -> $0"
    nsExec::ExecToLog 'schtasks /Run /TN 6gliveDeskPostUpdate'
    Pop $0
    DetailPrint "Post-update launch: run task -> $0"
    Sleep 2500
    nsExec::ExecToLog 'schtasks /Delete /TN 6gliveDeskPostUpdate /F'
    Pop $0
    done:
FunctionEnd
