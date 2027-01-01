; SPDX-License-Identifier: GPL-2.0-or-later
; Windows installer (Inno Setup 6), built by the 'package_installer' target.
; CMake passes AppVersion, PackageDir (the folder that also goes in the zip)
; and OutputDir on the command line.

#define PluginId "audio-transition-fix"
#define PluginName "Audio Transition Fix"
#define PluginUrl "https://github.com/hideo-app/obs-audio-transition-fix"

[Setup]
; Identifies the plugin in Windows: never change it, or upgrades break
AppId={{C8E508A4-AE51-46D4-9F00-F41D0DE4A0BF}
AppName={#PluginName} (OBS Studio plugin)
AppVersion={#AppVersion}
AppPublisher=hideo
AppPublisherURL={#PluginUrl}
AppSupportURL={#PluginUrl}
AppUpdatesURL={#PluginUrl}/releases
VersionInfoVersion={#AppVersion}
; Same folder as the zip: OBS loads plugins from here wherever it is installed
DefaultDirName={commonappdata}\obs-studio\plugins\{#PluginId}
DisableDirPage=yes
DisableProgramGroupPage=yes
DirExistsWarning=no
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
; Held by OBS while it runs: setup and uninstall ask to close it first
AppMutex=OBSStudioCore
CloseApplications=no
OutputDir={#OutputDir}
OutputBaseFilename={#PluginId}-{#AppVersion}-windows-x64-installer
Compression=lzma2
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "it"; MessagesFile: "compiler:Languages\Italian.isl"

[Messages]
en.SetupAppRunningError=OBS Studio is running.%n%nClose it, then click OK to continue, or Cancel to exit.
en.UninstallAppRunningError=OBS Studio is running.%n%nClose it, then click OK to continue, or Cancel to exit.
it.SetupAppRunningError=OBS Studio risulta in esecuzione.%n%nChiudilo, poi premi OK per continuare o Annulla per uscire.
it.UninstallAppRunningError=OBS Studio risulta in esecuzione.%n%nChiudilo, poi premi OK per continuare o Annulla per uscire.

[CustomMessages]
en.ObsVersion=This plugin needs OBS Studio 33.1.0, which was not found on this computer.%n%nInstall it anyway?
it.ObsVersion=Questo plugin richiede OBS Studio 33.1.0, che non risulta installato su questo computer.%n%nInstallarlo comunque?

[Files]
Source: "{#PackageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Code]
function ObsIsSupported: Boolean;
var
  Dir: String;
  MS, LS: Cardinal;
begin
  Result := False;
  if not RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', Dir) then
    if not RegQueryStringValue(HKLM32, 'SOFTWARE\OBS Studio', '', Dir) then
      exit;
  if GetVersionNumbers(AddBackslash(Dir) + 'bin\64bit\obs64.exe', MS, LS) then
    Result := (MS = (33 shl 16) or 1) and ((LS shr 16) = 0);
end;

// Only a warning: OBS may be installed later
function InitializeSetup: Boolean;
begin
  Result := ObsIsSupported or
    (SuppressibleMsgBox(CustomMessage('ObsVersion'), mbConfirmation, MB_YESNO, IDYES) = IDYES);
end;
