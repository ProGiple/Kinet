#ifndef MyAppVersion
  #define MyAppVersion "1.7.1"
#endif
#ifndef SourceDir
  #define SourceDir "..\..\dist\kinet-windows-x64"
#endif
#ifndef OutputDir
  #define OutputDir "..\..\dist"
#endif
#ifndef OutputBaseName
  #define OutputBaseName "kinet-windows-x64-setup"
#endif

#ifndef ArchAllowed
  #define ArchAllowed "x64compatible"
#endif
#ifndef ArchMode
  #define ArchMode "x64compatible"
#endif

[Setup]
AppId=Kinet-{#MyAppVersion}
AppName=Kinet {#MyAppVersion}
AppVersion={#MyAppVersion}
AppPublisher=Kinet
DefaultDirName={autopf}\Kinet\versions\{#MyAppVersion}
DefaultGroupName=Kinet
DisableDirPage=no
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBaseName}
Compression=lzma2
SolidCompression=yes
ChangesEnvironment=yes
ArchitecturesAllowed={#ArchAllowed}
ArchitecturesInstallIn64BitMode={#ArchMode}
PrivilegesRequired=lowest

[Tasks]
Name: "setactive"; Description: "Set Kinet {#MyAppVersion} as the active version ('current' & KINET_STDLIB_DIR)"; Flags: checkedonce
Name: "addpath"; Description: "Add active Kinet bin directory to User PATH"; Flags: checkedonce

[Files]
Source: "{#SourceDir}\bin\*"; DestDir: "{app}\bin"; Flags: ignoreversion
Source: "{#SourceDir}\stdlib\*"; DestDir: "{app}\stdlib"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#SourceDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Registry]
Root: HKCU; Subkey: "Environment"; ValueType: string; ValueName: "KINET_HOME"; ValueData: "{code:GetBaseDir}"; Tasks: setactive
Root: HKCU; Subkey: "Environment"; ValueType: string; ValueName: "KINET_STDLIB_DIR"; ValueData: "{code:GetActiveStdlibDir}"; Tasks: setactive
Root: HKCU; Subkey: "Environment"; ValueType: expandsz; ValueName: "Path"; ValueData: "{olddata};{code:GetActiveBinDir}"; Check: NeedsAddActivePath; Tasks: addpath

[Code]
function GetBaseDir(Param: string): string;
var
  AppDir, ParentDir: string;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  ParentDir := ExtractFileDir(AppDir);
  if CompareText(ExtractFileName(ParentDir), 'versions') = 0 then
    Result := ExtractFileDir(ParentDir)
  else
    Result := AppDir;
end;

function GetActiveBinDir(Param: string): string;
begin
  if WizardIsTaskSelected('setactive') then
    Result := AddBackslash(GetBaseDir('')) + 'current\bin'
  else
    Result := AddBackslash(ExpandConstant('{app}')) + 'bin';
end;

function GetActiveStdlibDir(Param: string): string;
begin
  Result := AddBackslash(GetBaseDir('')) + 'current\stdlib';
end;

function NeedsAddPath(Param: string): boolean;
var
  OrigPath: string;
begin
  if not RegQueryStringValue(HKEY_CURRENT_USER, 'Environment', 'Path', OrigPath) then
  begin
    Result := True;
    exit;
  end;
  Result := Pos(';' + Param + ';', ';' + OrigPath + ';') = 0;
end;

function NeedsAddActivePath(): boolean;
begin
  Result := NeedsAddPath(GetActiveBinDir(''));
end;

procedure UpdateCurrentJunction();
var
  BaseDir, CurrentPath, AppDir, CmdArgs: string;
  ResultCode: Integer;
begin
  BaseDir := GetBaseDir('');
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  if CompareText(BaseDir, AppDir) = 0 then
    exit;
  CurrentPath := AddBackslash(BaseDir) + 'current';
  CmdArgs := '/c if exist "' + CurrentPath + '" rmdir "' + CurrentPath + '" & mklink /J "' + CurrentPath + '" "' + AppDir + '"';
  Exec(ExpandConstant('{cmd}'), CmdArgs, '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('setactive') then
    UpdateCurrentJunction();
end;
