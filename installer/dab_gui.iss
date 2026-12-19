#define AppName "DAB SDR GUI"
#define AppExeName "dab_gui.exe"

#ifndef AppVersion
  #define AppVersion "0.1.5"
#endif

#ifndef SourceDir
  #define SourceDir "..\\dist\\install\\Release"
#endif

#ifndef OutputDir
  #define OutputDir "..\\dist\\installer"
#endif

#ifndef VCRedistPath
  #error Specify /DVCRedistPath=<absolute path to the Microsoft x64 VC++ Redistributable>
#endif
#define VCRedistVersion GetVersionNumbersString(VCRedistPath)

[Setup]
AppId={{F4BC4B7A-1F11-4D85-9F18-8C4C5705A2C8}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=dab-lib
PrivilegesRequired=admin
DefaultDirName={autopf64}\{#AppName}
DefaultGroupName={#AppName}
AllowNoIcons=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutputDir}
OutputBaseFilename=dab-sdr-gui-setup-{#AppVersion}
Compression=lzma
SolidCompression=yes
WizardStyle=modern
DisableDirPage=no
DisableProgramGroupPage=yes
UninstallDisplayIcon={app}\{#AppExeName}
LicenseFile={#SourceDir}\LICENSE

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "{#VCRedistPath}"; DestName: "vc_redist.x64.exe"; Flags: dontcopy
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExeName}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#AppExeName}"; Description: "Launch {#AppName}"; Flags: nowait postinstall skipifsilent; Check: CanLaunchApp


[Code]
var
  VCRedistRestartRequired: Boolean;

function HasVCRedistVersion(MinimumVersion: Int64): Boolean;
var
  Installed: Cardinal;
  InstalledVersionText: String;
  InstalledVersion: Int64;
begin
  Result := False;
  if not RegQueryDWordValue(HKLM64,
    'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64',
    'Installed', Installed) or (Installed <> 1) then
    Exit;
  if not RegQueryStringValue(HKLM64,
    'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64',
    'Version', InstalledVersionText) then
    Exit;
  if Copy(InstalledVersionText, 1, 1) = 'v' then
    Delete(InstalledVersionText, 1, 1);
  if StrToVersion(InstalledVersionText, InstalledVersion) then
    Result := ComparePackedVersion(InstalledVersion, MinimumVersion) >= 0;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  MinimumVersion: Int64;
  ExitCode: Integer;
begin
  Result := '';
  if VCRedistRestartRequired then
    Exit;
  if not StrToVersion('{#VCRedistVersion}', MinimumVersion) then
  begin
    Result := 'The bundled Visual C++ x64 runtime version could not be read.';
    Exit;
  end;

  if HasVCRedistVersion(MinimumVersion) then
  begin
    Log('Visual C++ x64 runtime: compatible version already installed.');
    Exit;
  end;

  try
    ExtractTemporaryFile('vc_redist.x64.exe');
  except
    Result := 'Could not extract the bundled Visual C++ x64 runtime: ' + GetExceptionMessage;
    Exit;
  end;

  if not Exec(ExpandConstant('{tmp}\vc_redist.x64.exe'),
    '/install /quiet /norestart', '', SW_HIDE, ewWaitUntilTerminated, ExitCode) then
  begin
    Result := 'Could not start the bundled Visual C++ x64 runtime installer: ' +
      SysErrorMessage(ExitCode);
    Exit;
  end;

  Log('Visual C++ x64 runtime: installer exit code ' + IntToStr(ExitCode));
  case ExitCode of
    0: Exit;
    1641, 3010:
      begin
        VCRedistRestartRequired := True;
        Exit;
      end;
    1638, -2147023258:
      { Another installer may have installed a compatible runtime meanwhile. }
      if HasVCRedistVersion(MinimumVersion) then
        Exit;
  end;
  Result := 'The Visual C++ x64 runtime installation failed (exit code ' +
    IntToStr(ExitCode) + '). See the setup log for details.';
end;

function NeedRestart: Boolean;
begin
  Result := VCRedistRestartRequired;
end;

function CanLaunchApp: Boolean;
begin
  Result := not VCRedistRestartRequired;
end;
