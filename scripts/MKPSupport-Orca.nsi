Unicode True
!include "MUI2.nsh"
!include "FileFunc.nsh"
!ifndef PAYLOAD
  !error "Define PAYLOAD with the verified runtime directory"
!endif
!ifndef OUTPUT
  !error "Define OUTPUT with the installer filename"
!endif
Name "MKPSupport Orca"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\MKPSupport Orca"
RequestExecutionLevel user
SetCompressor /SOLID lzma
!insertmacro MUI_PAGE_LICENSE "${PAYLOAD}\LICENSE.txt"
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"
Section
  SetShellVarContext current
  SetOutPath "$INSTDIR\app"
  File /r "${PAYLOAD}\*"
  CreateDirectory "$INSTDIR\app\data_dir"
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/NOINTEGRATION" $1
  IfErrors +2 0
  Goto write_uninstaller
  CreateDirectory "$SMPROGRAMS\MKPSupport Orca"
  CreateShortcut "$SMPROGRAMS\MKPSupport Orca\MKPSupport Orca.lnk" "$INSTDIR\app\orca-slicer.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\MKPSupportOrca" "DisplayName" "MKPSupport Orca"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\MKPSupportOrca" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
write_uninstaller:
  WriteUninstaller "$INSTDIR\Uninstall.exe"
SectionEnd
Section "Uninstall"
  SetShellVarContext current
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/NOINTEGRATION" $1
  IfErrors +2 0
  Goto remove_payload
  Delete "$SMPROGRAMS\MKPSupport Orca\MKPSupport Orca.lnk"
  RMDir "$SMPROGRAMS\MKPSupport Orca"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\MKPSupportOrca"
remove_payload:
  !include "${PAYLOAD}\..\uninstall-files.nsh"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR\app"
  RMDir "$INSTDIR"
SectionEnd
