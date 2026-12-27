# nskkzime パッケージ

Windows x64とWindows 11 ARM64用のSKK風IME。OSに合うZIPを選ぶ。
zenzによる推論サーバーを同梱した開発版で、署名・クリーン環境での導入確認はしていない。
モデル、SKK辞書、設定、学習データは含まない。

## 内容と前提

- `bin/` にIME DLL、推論サーバー（`nkkz-ime-server.exe`）、AppContainer用brokerを収録。
  設定と学習辞書の管理に使うGUI・CLI、入力検証アプリもここにある。
- `bin/x86/` に32bitアプリ用のIME DLLと入力検証アプリを収録。推論とGUIはOSと同じアーキテクチャで動く。
- ARM64版はARM64X DLLを使い、ARM64・ARM64EC・x64アプリで入力できる。
- `bin/nskkzime_setup.exe`: 導入・検証・更新・復旧・登録解除を行う専用CLI
- `tools/`: 開発用のPowerShell入口とZIP検査スクリプト
- `manifest.json`: 各ファイルのSHA-256とビルド情報
- `tools/scoop.ps1`: Scoopから専用CLIを通常権限で起動する処理
- Visual C++ v14 Redistributable のx64とx86が必要（同梱しない）。
  x64用の再頒布パッケージはARM64用のランタイムも含む。
- x64版のzenzにはAVX2/FMA/F16C/BMI2、ARM64版にはArmv8-Aが必要。
  `.\bin\nskkzime_config.exe --check-cpu` で確認できる。
- 推奨モデルは zenz-v3.2-small の `ggml-model-Q5_K_M.gguf`。
  SHA-256は `29c223d4c23327b80fd13ebb5ab2555057a46317997d5da391584ffbef0db673`。

```powershell
.\bin\nskkzime_setup.exe --action Verify # 展開したファイルの検査（PowerShell 7は不要）
```

## ARM64実験版からの移行

実験版と通常版は同じIME登録を使う。実験版を登録中なら、使用中のアプリを閉じ、
本人のARM64版PowerShell 7を管理者として開く。実験版の展開先で次のコマンドを実行する。

```powershell
.\tools\install-arm64x.ps1 -Action Unregister
```

登録を解除したら、サインアウトして再度サインインし、通常版を導入する。
既定の設定と学習辞書は引き続き使える。実験版の専用設定 `-BrokerConfig` と復旧用の版は引き継がない。

## 導入・更新・解除

使用中のアプリを閉じ、展開したフォルダーで通常権限の端末を使う。PowerShell 7は不要。
変更操作では専用CLIがUACを要求するので、同じ本人のアカウントで承認する。
パッケージ化されたアプリの内蔵端末など、データの仮想化を検出した場合は変更前に停止する。
その場合はExplorerから通常の端末を開き、表示された理由を確認する。

```powershell
.\bin\nskkzime_setup.exe --action Install    # 導入・更新
.\bin\nskkzime_setup.exe --action Status     # 登録中の版と、戻せる版の一覧
.\bin\nskkzime_setup.exe --action Rollback --version '<Statusで確認した版ID>'
.\bin\nskkzime_setup.exe --action Recover    # 失敗・中断した更新を元に戻す
.\bin\nskkzime_setup.exe --action Unregister # 登録の解除（ファイルと設定は残す）
```

`%ProgramFiles%\nskkzime\versions\<版ID>` に配置して登録し、brokerをサインイン時に起動するよう登録する。
起動中のアプリは古いDLLを使い続けるので、起動し直すかサインアウト・サインインする。
管理者として直接CLIを起動した場合、brokerは次のサインイン時に起動する。
検証とStatusは昇格しない。旧版の登録と更新記録も、新しいCLIで検証・復旧する。
導入ログは、保護された配置先を確認した後に `%ProgramFiles%\nskkzime\setup.log` へ保存する。
配布物は無署名。ハッシュ検証はファイルの整合性を検査し、発行元の身元は保証しない。
EXE形式でも、会社のEDRや実行ポリシーで停止する場合がある。

導入後は入力モード「あ／ア／A／Ａ」の右クリックメニューから「設定…」を開く。
「辞書」で標準辞書をダウンロードする。zenzを使う場合は「AI推論 (zenz)」で推奨モデルも取得し、
「zenz による変換を使う」をオンにする。手元のファイルも指定できる。
「保存」を押してから、x64版は `bin/ime_probe.exe`、ARM64版は `bin/ime_probe-arm64.exe` で入力を確認する。
推論サーバーは同梱版を使う。

### 旧版の保持と復旧

ZIPとScoopのどちらから導入しても、`Install` が成功すると登録中の版と直近3版を残し、それより古いIME本体を削除する。
版は登録した順に数える。同じ版IDで入れ直しても枠は増えず、`Rollback` で戻した版は登録順の先頭に移る。
整理機能を初めて使うPCでは、導入前に登録されている版を優先し、ほかの旧版の順序はフォルダーの作成日時から推定する。

使用中などで削除できない版は、次に `Install` が成功したときに再試行する。理由は `setup.log` で確認できる。
`Status` の `AvailableVersions` は戻せる版IDを新しい順に示す。削除を始めた版は、完了まで `PendingRemoval` に表示する。
IME本体を戻すには `Rollback` に版IDを指定する。設定や学習辞書は引き続き現在のファイルを使うため、
旧版がその形式に対応しているか確認する。

## ライセンス

本体はMIT License（`LICENSE`）。依存ライブラリ・データのライセンスは `licenses/` を参照。
nlohmann/json、skk-zenz、llama.cppはMIT、Unicode対応表はUnicode License v3。
x64版はazooKey版のllama.cpp、ARM64版はupstream v0.6.0にzenz対応の差分を適用したものを使う。
モデルは別途取得し、そのライセンス（モデルカードではApache-2.0）に従う。

## 完全削除

`Unregister` はIMEの登録と、このユーザーのbrokerの起動登録を解除する。プログラムとユーザーデータは残す。
本体も削除する場合は、登録解除が成功したことを `Status` で確認し、別のIMEへ切り替えて
サインアウト・サインインする。ほかにサインイン中のユーザーがいれば、そのアプリも終了する。
使用中のDLLを残したまま削除しない。

その後、管理者のWindows PowerShellで本体の保存先を確認して削除する。

```powershell
$installRoot = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'nskkzime'
Get-Content -LiteralPath (Join-Path $installRoot 'install-root.json') # product が nskkzime であることを確認
Remove-Item -LiteralPath $installRoot -Recurse
```

設定・学習辞書も不要な場合だけ、使用する本人の通常権限のPowerShellで
`%LOCALAPPDATA%\nskkzime` を削除する。`NSKKZIME_CONFIG` で指定した別の設定ファイルと、
別の場所に保存したSKK辞書・モデルは、この手順では削除しない。

既定の設定・学習辞書・キャッシュ・診断ログをすべて削除する場合は、通常権限で実行する。

```powershell
$dataRoot = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'nskkzime'
Remove-Item -LiteralPath $dataRoot -Recurse
```
