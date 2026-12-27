# nskkzime

nskkzime（**nekomimist's skk zenz ime**）は、DDSKK風の操作で入力するWindows用の日本語IME。
[zenz](https://huggingface.co/Miwa-Keita/zenz-v3.2-small-gguf)による候補の採点と生成を組み合わせる。
zenzの処理は、同じ作者の[skk-zenz](https://github.com/nekomimist/skk-zenz)（Emacs用）から移植している。個人用の開発版。

- SKK辞書（UTF-8／EUC-JP、複数可）による変換、送り仮名、abbrev、単語登録、学習と削除
- zenzによる候補の生成（辞書にない読み・長い読み）と、文脈に応じた辞書候補の採点
- Windows x64とWindows 11 ARM64に対応。ARM64版はARM64X DLLでARM64・ARM64EC・x64アプリに対応
- 両版で32bitアプリ（x86 DLL）、Windows検索・Microsoft Store（AppContainer）に対応
- 推論は別プロセスで行い、止まっても辞書入力は続けられる

## ビルド

PowerShell 7、Visual Studio 2022 Build Tools（C++、Windows SDK、C++ CMake tools）、`hf` CLIが必要。

```powershell
.\scripts\prepare-zenz.ps1
.\scripts\build.ps1 -Configuration Release
```

上記はx64版の手順。出力は `out/build/windows-x64-zenz/Release/`。
ARM64版のビルド手順は[開発文書](docs/DEVELOPMENT.md#arm64版)を参照。

## 導入

Windows x64とWindows 11 ARM64で同じコマンドを使う。ScoopはOSに合うZIPを選ぶ。
ARM64実験版を登録している場合は、先に実験版のフォルダーで
`.\tools\install-arm64x.ps1 -Action Unregister` を実行する。
[実験版からの移行](docs/PACKAGE_README.md#arm64実験版からの移行)も参照。

Scoopから導入する場合は、使用する本人が非パッケージ版のPowerShellを
Explorer／スタートメニューから直接起動し、次のコマンドを実行する。通常権限でよい。
アプリの内蔵端末など、データが仮想化される実行環境では、起動登録が別の場所へ保存されるのを防ぐために導入処理を停止する。

```powershell
scoop bucket add extras
scoop bucket add nekomimist https://github.com/nekomimist/scoop-bucket
scoop install nekomimist/nskkzime
```

Visual C++ランタイム（x64・x86）も導入する。IME登録は専用EXEが行い、PowerShell 7の追加導入は不要。
登録時のUACは同じ本人のアカウントで承認する。配布物は無署名で、EDRでの許可は保証しない。

IME本体は `%ProgramFiles%\nskkzime` に配置し、Scoopのフォルダーにも
取得したパッケージを保持する。導入・更新・解除は同じ管理ユーザーが行う。Scoopのglobal installは対象外。

更新時は使用中のアプリを閉じて `scoop update`、`scoop update nskkzime` を実行する。
更新に成功すると、登録中のIME本体と直近3版を復旧用に残す。詳しくは [旧版の保持と復旧](docs/PACKAGE_README.md#旧版の保持と復旧) を参照。
Scoopの展開先に残る旧版を削除するには `scoop cleanup nskkzime` を実行する。
旧版のダウンロードキャッシュも整理する場合は `--cache` を付ける。

`scoop uninstall nskkzime` はIME登録とbrokerの起動登録を解除し、
本体・設定・学習辞書は保持する。本体も削除する場合は [完全削除](docs/PACKAGE_README.md#完全削除) を参照。

ZIPで導入する場合は [GitHub Releases](https://github.com/nekomimist/nskkzime/releases) から取得し、
展開先の `README.md` に従う。

手元でビルドしたx64版を導入する場合は、スタートメニューからPowerShell 7を管理者として起動し、
次のコマンドを実行する。

```powershell
.\scripts\register-dev.ps1
```

導入後、Windowsの入力方式からnskkzimeを選び、C-jでかな入力にする。
入力モード「あ／ア／A／Ａ」を右クリックし、「設定…」を開く。
「辞書」で「標準辞書をダウンロード」を押すと、SKKのL辞書が一覧に加わる。
zenzを使う場合は「AI推論 (zenz)」で推奨モデルをダウンロードし、「zenz による変換を使う」をオンにする。
「保存」を押し、IMEを使うアプリを起動し直す。

## 文書

- [使い方と仕様](docs/USAGE.md) — キー操作、設定、辞書、zenz、DDSKKとの違い
- [構成](docs/ARCHITECTURE.md) — 入力コア、辞書と学習、推論、AppContainer、保存場所
- [開発](docs/DEVELOPMENT.md) — ビルド、テスト、配布、ARM64版、評価

## ライセンス

同梱の依存ライブラリ・データのライセンスは [third_party](third_party/README.md) を参照。
本体は [MIT License](LICENSE)。
