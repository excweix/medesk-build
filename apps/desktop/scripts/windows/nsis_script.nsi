; Set search path
!addincludedir "${__FILEDIR__}"

; Installer initial constants
!define PRODUCT_NAME "medesk"
!define PRODUCT_VERSION "${VERSION}"
!define PRODUCT_VERSION_NUMERIC "${VERSION_NUMERIC}"
!define PRODUCT_PUBLISHER "medesk"
!define PRODUCT_WEB_SITE "https://www.crossdesk.cn/"
!define APP_NAME "medesk"
!define UNINSTALL_REG_KEY "medesk"
!define PRODUCT_SERVICE_NAME "medeskService"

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
!ifdef MEDESK_WITH_VDD
!insertmacro MUI_PAGE_COMPONENTS
!endif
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
Var UpdateMode

Function .onInit
    ${GetParameters} $0
    ClearErrors
    ${GetOptions} $0 "/MEDESK_UPDATE" $1
    StrCpy $UpdateMode 0
    ${IfNot} ${Errors}
        StrCpy $UpdateMode 1
    ${EndIf}
FunctionEnd

Name "${PRODUCT_NAME} ${PRODUCT_VERSION}"
OutFile "medesk-win-x64-${PRODUCT_VERSION}.exe"
VIProductVersion "${PRODUCT_VERSION_NUMERIC}"
VIAddVersionKey /LANG=2052 "CompanyName" "medesk"
VIAddVersionKey /LANG=2052 "FileDescription" "medesk Installer"
VIAddVersionKey /LANG=2052 "FileVersion" "${PRODUCT_VERSION}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "Copyright (C) CrossDesk contributors"
VIAddVersionKey /LANG=2052 "OriginalFilename" "medesk-win-x64-${PRODUCT_VERSION}.exe"
VIAddVersionKey /LANG=2052 "ProductName" "${PRODUCT_NAME}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${PRODUCT_VERSION}"
InstallDir "$PROGRAMFILES\medesk"
InstallDirRegKey HKCU "Software\${PRODUCT_NAME}" "InstallDir"
ShowInstDetails show

Section "medesk"
    SectionIn RO
    IfFileExists "$INSTDIR\CrossDesk.exe" wrongInstallDir 0
    Goto installDirOK
wrongInstallDir:
    MessageBox MB_ICONSTOP|MB_OK "Choose a different folder. medesk cannot be installed over CrossDesk." /SD IDOK
    Abort
installDirOK:
    ; The updater has already coordinated shutdown. Never kill unrelated
    ; instances by name during an unattended upgrade.
    ${If} $UpdateMode = 1
        Goto installApp
    ${EndIf}
    ; Check if medesk is running
    StrCpy $1 "medesk.exe"
    
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0  ;
        MessageBox MB_ICONQUESTION|MB_YESNO "medesk is running. Do you want to close it and continue the installation?" IDYES closeApp IDNO cancelInstall
    ${Else}
        Goto installApp
    ${EndIf}

closeApp:
    nsProcess::_KillProcess "$1"
    Pop $R0
    Sleep 500
    Goto installApp

cancelInstall:
    SetDetailsPrint both
    MessageBox MB_ICONEXCLAMATION|MB_OK "Installation has been aborted."
    Abort

installApp:
    Call StopInstalledService

    SetOutPath "$INSTDIR"
    ; The signed release determines file versions, not filesystem timestamps.
    SetOverwrite on

    ; Main application executable path
    File /oname=medesk.exe "..\..\..\..\build\windows\x64\release\medesk.exe"
    File "..\..\..\..\build\windows\x64\release\medesk_updater.exe"
    ; Bundle service-side binaries required by the Windows service flow
    File "..\..\..\..\build\windows\x64\release\medesk_service.exe"
    File "..\..\..\..\build\windows\x64\release\medesk_session_helper.exe"
    File "..\..\..\..\build\windows\x64\release\medesk_privacy_cursor_helper.exe"
    File "..\..\..\..\build\windows\x64\release\medesk_privacy_window.dll"
    ; Require the Slint runtime so an incomplete build cannot be packaged.
    File "..\..\..\..\build\windows\x64\release\slint_cpp.dll"
    ; Bundle the remaining runtime DLLs from the release output directory
    File /x medesk_privacy_window.dll /x slint_cpp.dll "..\..\..\..\build\windows\x64\release\*.dll"
    Call RegisterInstalledService

    ; Replace an existing per-user Run entry only after the new binary is in
    ; place. A fresh installation must not opt the user into auto-start.
    ClearErrors
    ExecWait '"$INSTDIR\medesk.exe" --autostart-migrate' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        MessageBox MB_ICONEXCLAMATION|MB_OK "Could not migrate medesk auto-start. Open medesk and enable Auto Start again."
    ${EndIf}

    ; Write uninstall information
    WriteUninstaller "$INSTDIR\uninstall.exe"

    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayName" "${PRODUCT_NAME}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "Publisher" "${PRODUCT_PUBLISHER}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "URLInfoAbout" "${PRODUCT_WEB_SITE}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\medesk.exe"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\${UNINSTALL_REG_KEY}" "NoRepair" 1
    WriteRegStr HKCU "Software\${PRODUCT_NAME}" "InstallDir" "$INSTDIR"
SectionEnd

!ifdef MEDESK_WITH_VDD
; Opt-in, never runs during the app startup or normal silent upgrades.
Section /o "虚拟显示屏（仅在被控电脑安装）" SEC_VDD
    ${If} $UpdateMode = 1
        Goto doneVdd
    ${EndIf}
    SetOutPath "$INSTDIR\VirtualDisplayDriver"
    File "vdd-payload\MttVDD.inf"
    File "vdd-payload\MttVDD.cat"
    File "vdd-payload\MttVDD.dll"
    File "vdd-payload\VDD-LICENSE"
    ClearErrors
    ExecWait '"$INSTDIR\medesk.exe" --install-virtual-display' $0
    ${If} ${Errors}
        DetailPrint "无法启动虚拟显示驱动安装。"
    ${ElseIf} $0 = 10
        SetRebootFlag true
        DetailPrint "已安装虚拟显示驱动，重启 Windows 后启用。"
    ${ElseIf} $0 = 3
        DetailPrint "现有虚拟显示驱动未启动，请在设备管理器中检查或启用。"
    ${ElseIf} $0 != 0
        DetailPrint "虚拟显示驱动未安装成功，错误码：$0；请勿拔显示器。"
    ${Else}
        DetailPrint "虚拟显示驱动已就绪；拔屏前请在 Windows 显示设置确认。"
    ${EndIf}
    SetOutPath "$INSTDIR"
doneVdd:
SectionEnd
!endif

!ifdef MEDESK_WITH_DESKFLOW
Section "内网键鼠共享 (Deskflow)"
    ; The pinned portable engine is a separate application, not a service.
    SetOutPath "$INSTDIR\Deskflow"
    File /r /x "deskflow.exe" "deskflow-payload\*.*"
    SetOutPath "$INSTDIR"
SectionEnd
!endif

Section -AdditionalIcons
    ; Desktop shortcut
    CreateShortCut "$DESKTOP\${PRODUCT_NAME}.lnk" "$INSTDIR\medesk.exe" "" "$INSTDIR\medesk.exe"

    ; Start menu shortcut
    CreateShortCut "$SMPROGRAMS\${PRODUCT_NAME}.lnk" "$INSTDIR\medesk.exe" "" "$INSTDIR\medesk.exe"
SectionEnd

Section "Uninstall"
    ; Check if medesk is running
    StrCpy $1 "medesk.exe"
    
    nsProcess::_FindProcess "$1"
    Pop $R0
    ${If} $R0 = 0
        MessageBox MB_ICONQUESTION|MB_YESNO "medesk is running. Do you want to close it and uninstall?" IDYES closeApp IDNO cancelUninstall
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
    ExecWait '"$INSTDIR\medesk.exe" --autostart-uninstall' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        MessageBox MB_ICONEXCLAMATION|MB_OK "Could not remove medesk auto-start. Remove any remaining medesk Autostart tasks in Task Scheduler."
    ${EndIf}
    Call un.UnregisterInstalledService

    ; Remove our copies only. The shared Windows driver stays installed.
    Delete "$INSTDIR\VirtualDisplayDriver\MttVDD.inf"
    Delete "$INSTDIR\VirtualDisplayDriver\MttVDD.cat"
    Delete "$INSTDIR\VirtualDisplayDriver\MttVDD.dll"
    Delete "$INSTDIR\VirtualDisplayDriver\VDD-LICENSE"
    RMDir "$INSTDIR\VirtualDisplayDriver"

    ; Delete main executable and uninstaller
    Delete "$INSTDIR\medesk.exe"
    Delete "$INSTDIR\medesk_updater.exe"
    Delete "$INSTDIR\medesk_service.exe"
    Delete "$INSTDIR\medesk_session_helper.exe"
    Delete "$INSTDIR\medesk_privacy_cursor_helper.exe"
    Delete "$INSTDIR\medesk_privacy_window.dll"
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

    ; Recursively delete medesk folder in user AppData
    RMDir /r "$APPDATA\medesk"
    RMDir /r "$LOCALAPPDATA\medesk"
SectionEnd

; ------ Functions ------
Function LaunchApp
    ${If} $UpdateMode = 1
        Return
    ${EndIf}
    Exec "$INSTDIR\medesk.exe"
FunctionEnd

Function .onInstFailed
    SetErrorLevel 1
FunctionEnd

Function StopInstalledService
    IfFileExists "$INSTDIR\medesk.exe" 0 stop_with_sc
    IfFileExists "$INSTDIR\medesk_service.exe" 0 stop_with_sc

    DetailPrint "Stopping existing medesk service"
    ExecWait '"$INSTDIR\medesk.exe" --service-stop' $0
    ${If} $0 = 0
        Return
    ${EndIf}

stop_with_sc:
    DetailPrint "Stopping existing medesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the existing medesk service. The installation will be aborted."
        Abort
    ${EndIf}
    Sleep 1500
FunctionEnd

Function RegisterInstalledService
    IfFileExists "$INSTDIR\medesk.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\medesk_service.exe" 0 missing_service_binary
    IfFileExists "$INSTDIR\medesk_session_helper.exe" 0 missing_service_binary

    DetailPrint "Registering medesk service"
    ExecWait '"$INSTDIR\medesk.exe" --service-install' $0
    ${If} $0 != 0
        MessageBox MB_ICONSTOP|MB_OK "Failed to register the medesk service. The installation will be aborted."
        Abort
    ${EndIf}

    ; Start now so the first connection can negotiate lock-screen support.
    ; Service registration still preserves manual vs. boot startup policy.
    ClearErrors
    ExecWait '"$INSTDIR\medesk.exe" --service-start' $0
    ${If} ${Errors}
    ${OrIf} $0 != 0
        DetailPrint "medesk service registered but not started. Check sc.exe query medeskService."
    ${EndIf}
    DetailPrint "medesk service registered"

    Return

missing_service_binary:
    MessageBox MB_ICONSTOP|MB_OK "medesk service files are missing from the installer package. The installation will be aborted."
    Abort
FunctionEnd

Function un.UnregisterInstalledService
    ; Also disarm unattended startup when removal must fall back to sc.exe.
    SetRegView 64
    DeleteRegKey HKLM "Software\medesk\Unattended"
    SetRegView 32
    IfFileExists "$INSTDIR\medesk.exe" 0 unregister_with_sc

    DetailPrint "Stopping medesk service"
    ExecWait '"$INSTDIR\medesk.exe" --service-stop' $0
    ${If} $0 = 0
        DetailPrint "Removing medesk service"
        ExecWait '"$INSTDIR\medesk.exe" --service-uninstall' $0
        ${If} $0 = 0
            Return
        ${EndIf}
    ${EndIf}

unregister_with_sc:
    DetailPrint "Removing medesk service via Service Control Manager"
    ExecWait '"$SYSDIR\sc.exe" stop ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
    ${AndIf} $0 != 1062
        MessageBox MB_ICONSTOP|MB_OK "Failed to stop the medesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
    Sleep 1500

    ExecWait '"$SYSDIR\sc.exe" delete ${PRODUCT_SERVICE_NAME}' $0
    ${If} $0 != 0
    ${AndIf} $0 != 1060
        MessageBox MB_ICONSTOP|MB_OK "Failed to remove the medesk service. Uninstall will be aborted."
        Abort
    ${EndIf}
FunctionEnd
