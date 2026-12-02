; android-remote Windows インストーラー (Inno Setup 6)
;
; 使い方:
;   iscc /DAPP_VERSION=1.1.0 /DSRC_DIR=<ビルド済み dist\windows のパス> windows.iss
;   - APP_VERSION は native/version.h の APP_VERSION と一致させる
;     (GitHub Actions の release ワークフローが自動で渡す)
;   - SRC_DIR は build-windows.sh の成果物フォルダ (exe + DLL + ini + README.txt)
; 成果物: dist\release\android-remote-windows-installer.exe
;   インストール先に installer.marker を置くため、クライアントは
;   自分をインストーラー版と判定し、更新時はインストーラー形式の
;   アセットをダウンロードして起動する (置き換えは Inno Setup 側)。

#ifndef APP_VERSION
  #define APP_VERSION "1.1.0"
#endif
#ifndef SRC_DIR
  #define SRC_DIR "..\dist\windows"
#endif
#ifndef OUT_DIR
  #define OUT_DIR "..\dist\release"
#endif

[Setup]
AppId={{FC565F61-6547-42DD-A013-4EE7FA982623}
AppName=android-remote
AppVersion={#APP_VERSION}
AppVerName=android-remote {#APP_VERSION}
DefaultDirName={autopf}\android-remote
DefaultGroupName=android-remote
UninstallDisplayName=android-remote
OutputDir={#OUT_DIR}
OutputBaseFilename=android-remote-windows-installer
Compression=lzma2
SolidCompression=yes
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
PrivilegesRequired=lowest
WizardStyle=modern

[Languages]
Name: "japanese"; MessagesFile: "compiler:Languages\Japanese.isl"

[Tasks]
Name: "desktopicon"; Description: "デスクトップにショートカットを作る"; GroupDescription: "追加アイコン:"; Flags: unchecked

[Files]
; クライアント本体一式 (remote-client.ini はユーザーの設定なので、
; 更新インストールで上書きしないよう onlyifdoesntexist を付ける)
Source: "{#SRC_DIR}\remote-client.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SRC_DIR}\*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SRC_DIR}\README.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SRC_DIR}\remote-client.ini"; DestDir: "{app}"; Flags: onlyifdoesntexist
Source: "installer.marker"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\android-remote"; Filename: "{app}\remote-client.exe"
Name: "{group}\android-remote をアンインストール"; Filename: "{uninstallexe}"
Name: "{autodesktop}\android-remote"; Filename: "{app}\remote-client.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\remote-client.exe"; Description: "android-remote を起動する"; Flags: nowait postinstall skipifsilent
