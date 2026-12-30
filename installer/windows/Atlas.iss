; Atlas Windows installer (Inno Setup 6.3 or newer). It installs Atlas.vst3
; and Atlas FX.vst3 in the chosen VST3 folder, which defaults to
; C:\Program Files\Common Files\VST3. It also puts the Factory
; banks and every library's folders, as installer/stage_library.cmake lays
; them out, into the Atlas folder in the Documents of the user running it.
; .github/workflows/release.yml builds it on every push to dev and main; by
; hand, from the repository root:
;
;   cmake -DDESTINATION=build/library -P installer/stage_library.cmake
;   ISCC.exe /DAppVersion=2.0.0 /DOutputName=Atlas-2.0.0-Windows installer\windows\Atlas.iss
;
; AppVersion is the version in CMakeLists.txt (project(Atlas VERSION ...)).
; SourceDir, FxSourceDir, LibraryDir, OutputDir and OutputName default to a
; build in build/. The uninstaller removes both bundles and the Factory
; presets it installed. It keeps folders holding the user's own files.

#ifndef AppVersion
  #error Pass /DAppVersion=<version>, the version in CMakeLists.txt
#endif
#ifndef SourceDir
  #define SourceDir "..\..\build\Atlas_artefacts\Release\VST3"
#endif
#ifndef FxSourceDir
  #define FxSourceDir "..\..\build\AtlasFX_artefacts\Release\VST3"
#endif
#ifndef LibraryDir
  #define LibraryDir "..\..\build\library"
#endif
#ifndef OutputDir
  #define OutputDir "..\..\dist"
#endif
#ifndef OutputName
  #define OutputName "Atlas-" + AppVersion + "-Windows"
#endif

[Setup]
; Fixed for the life of the product so that a newer installer upgrades the
; older one in place instead of adding a second entry in Apps & features.
AppId={{E0C2F1A4-6B3D-4F57-9A1E-2C8B5D7F3A10}
AppName=Atlas
AppVersion={#AppVersion}
AppVerName=Atlas {#AppVersion}
AppPublisher=Blind Producers
AppPublisherURL=https://github.com/blindproducers/atlas
AppSupportURL=https://github.com/blindproducers/atlas/issues
AppUpdatesURL=https://github.com/blindproducers/atlas/releases
; The plug-in is 64-bit only.
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
; Common Files needs administrator rights.
PrivilegesRequired=admin
; Both bundles go directly in the chosen VST3 folder.
DefaultDirName={commoncf64}\VST3
AppendDefaultDirName=no
DirExistsWarning=no
DisableDirPage=no
UsePreviousAppDir=yes
DisableProgramGroupPage=yes
; The uninstaller must not sit among the plug-ins.
UninstallFilesDir={commonpf}\Blind Producers\Atlas
UninstallDisplayName=Atlas {#AppVersion}
LicenseFile=..\..\LICENSE
OutputDir={#OutputDir}
OutputBaseFilename={#OutputName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; Standard Windows controls throughout, so screen readers read every page.
ShowLanguageDialog=no
; The library goes to the Documents of the user running Setup on purpose.
UsedUserAreasWarning=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[InstallDelete]
; A previous bundle may hold files this version no longer ships.
Type: filesandordirs; Name: "{app}\Atlas.vst3"
Type: filesandordirs; Name: "{app}\Atlas FX.vst3"

[Files]
Source: "{#SourceDir}\Atlas.vst3\*"; DestDir: "{app}\Atlas.vst3"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#FxSourceDir}\Atlas FX.vst3\*"; DestDir: "{app}\Atlas FX.vst3"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#LibraryDir}\*"; DestDir: "{code:AtlasFolder}"; Flags: ignoreversion recursesubdirs createallsubdirs

[UninstallDelete]
Type: filesandordirs; Name: "{app}\Atlas.vst3"
Type: filesandordirs; Name: "{app}\Atlas FX.vst3"

[Messages]
; The folder page asks for the VST3 folder, not an application folder.
SelectDirDesc=Where should Atlas and Atlas FX be installed?
SelectDirLabel3=VST3 folder

[Code]
// The Atlas folder, as LoadSave::getDataDirectory finds it. Atlas moves a
// library still in Documents\Alessio Plugins\Atlas to Documents\Blind
// Producers Plugins\Atlas the first time it runs (or keeps using it when both
// exist), so the files go to the old one while it exists.
function AtlasFolder(Param: String): String;
begin
  Result := ExpandConstant('{userdocs}\Alessio Plugins\Atlas');
  if not DirExists(Result) then
    Result := ExpandConstant('{userdocs}\Blind Producers Plugins\Atlas');
end;
