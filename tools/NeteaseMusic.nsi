Unicode true
ManifestDPIAware true
RequestExecutionLevel user
SetCompressor /SOLID lzma
CRCCheck force
!include "MUI2.nsh"
!include "x64.nsh"
!include "WinVer.nsh"

!ifndef PRODUCT
  !define PRODUCT "戏音"
!endif
!define ARP "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT}"
Name "${PRODUCT}"
OutFile "${SETUP_EXE}"
InstallDir "$LOCALAPPDATA\Programs\${PRODUCT}"
InstallDirRegKey HKCU "${ARP}" "InstallLocation"
Icon "${APP_ICON}"
UninstallIcon "${APP_ICON}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "戏音"
VIAddVersionKey /LANG=2052 "FileDescription" "戏音 Windows x64 安装程序"
VIAddVersionKey /LANG=2052 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=2052 "LegalCopyright" "戏音"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\戏音.exe"
!define MUI_FINISHPAGE_RUN_NOTCHECKED
!insertmacro MUI_PAGE_WELCOME
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE CheckInstallDirectory
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Function .onInit
  SetShellVarContext current
  ${IfNot} ${IsNativeAMD64}
  ${OrIfNot} ${AtLeastWin10}
    MessageBox MB_ICONSTOP "戏音需要 Windows 10 或 11 的 x64 版本。" /SD IDOK
    SetErrorLevel 2
    Abort
  ${EndIf}
FunctionEnd

Function CheckInstallDirectory
  ; Preserve a single registered installation and never overwrite files in an
  ; unrelated directory. This also runs for command-line /D installs.
  ReadRegStr $R0 HKCU "${ARP}" "InstallLocation"
  StrCmp $R0 "" fresh
  GetFullPathName $R1 "$R0\戏音.exe"
  GetFullPathName $R2 "$INSTDIR\戏音.exe"
  StrCmp $R1 $R2 compatible
  IfFileExists "$R1" 0 fresh
  MessageBox MB_ICONEXCLAMATION "戏音已安装在：$\r$\n$R0$\r$\n$\r$\n可继续使用原目录覆盖安装。如需换目录，请先从 Windows 设置卸载旧版，登录和设置会保留。" /SD IDOK
  SetErrorLevel 4
  Abort
fresh:
  ClearErrors
  FindFirst $R0 $R1 "$INSTDIR\*"
  IfErrors compatible
next:
  StrCmp $R1 "." skip
  StrCmp $R1 ".." skip
  FindClose $R0
  MessageBox MB_ICONEXCLAMATION "请选择一个空文件夹，或新建 戏音 文件夹。" /SD IDOK
  SetErrorLevel 4
  Abort
skip:
  ClearErrors
  FindNext $R0 $R1
  IfErrors finished
  Goto next
finished:
  FindClose $R0
compatible:
  ClearErrors
  SetErrorLevel 0
FunctionEnd

Section "戏音"
  SetShellVarContext current
  Call CheckInstallDirectory
  ClearErrors
  SetOutPath "$INSTDIR"
  IfErrors directoryError
  SetOverwrite on
  ; Check the running EXE before changing any app-local DLLs.
  IfFileExists "$INSTDIR\戏音.exe" 0 deploy
  ClearErrors
  FileOpen $0 "$INSTDIR\戏音.exe" a
  IfErrors locked
  FileClose $0
deploy:
  File /oname=戏音.exe "${APP_EXE}"
  File "${CRT_DIR}\msvcp140.dll"
  File "${CRT_DIR}\msvcp140_atomic_wait.dll"
  File "${CRT_DIR}\vcruntime140.dll"
  File "${CRT_DIR}\vcruntime140_1.dll"
  File "${CRT_DIR}\vcruntime140_threads.dll"
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}.lnk" "$INSTDIR\戏音.exe"
  WriteRegStr HKCU "${ARP}" "DisplayName" "${PRODUCT}"
  WriteRegStr HKCU "${ARP}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${ARP}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${ARP}" "DisplayIcon" "$INSTDIR\戏音.exe,0"
  WriteRegStr HKCU "${ARP}" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
  WriteRegDWORD HKCU "${ARP}" "NoModify" 1
  WriteRegDWORD HKCU "${ARP}" "NoRepair" 1
  Goto done
directoryError:
  MessageBox MB_ICONEXCLAMATION "安装目录不可写。请选择当前用户可写的文件夹。" /SD IDOK
  SetErrorLevel 5
  Abort
locked:
  MessageBox MB_ICONEXCLAMATION "请先从 戏音 的系统托盘菜单选择「退出」，再运行安装程序。" /SD IDOK
  SetErrorLevel 3
  Abort
done:
SectionEnd

Section "Uninstall"
  SetShellVarContext current
  ClearErrors
  Delete "$INSTDIR\戏音.exe"
  IfFileExists "$INSTDIR\戏音.exe" locked
  Delete "$INSTDIR\msvcp140.dll"
  Delete "$INSTDIR\msvcp140_atomic_wait.dll"
  Delete "$INSTDIR\vcruntime140.dll"
  Delete "$INSTDIR\vcruntime140_1.dll"
  Delete "$INSTDIR\vcruntime140_threads.dll"
  Delete "$SMPROGRAMS\${PRODUCT}.lnk"
  DeleteRegKey HKCU "${ARP}"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"
  ; Login, preferences and caches are not part of the installation.
  Goto done
locked:
  MessageBox MB_ICONEXCLAMATION "请先从 戏音 的系统托盘菜单选择「退出」，再卸载。" /SD IDOK
  SetErrorLevel 3
  Abort
done:
SectionEnd
