# 開発

## ビルドとテスト

PowerShell 7とVisual Studio 2022 Build Toolsを使う。C++、Windows SDK、C++ CMake toolsをインストールする。
実モデルを取得する場合は `hf` CLIも用意する。モデルを省いてビルドするには `prepare-zenz.ps1` に `-SkipModel` を付ける。

```powershell
.\scripts\prepare-zenz.ps1                 # 固定版のllama.cppとモデルを out/ へ取得・検査
.\scripts\build.ps1 -Configuration Release # x64とx86をビルドしてCTestを実行
```

- 出力は `out/build/windows-x64-zenz/Release/`、x86のDLLと検証アプリはその `x86/`。
- `-X86` はx86側だけ、`-TestOnly` はllama.cppなしの軽量構成（配布不可）、`-Jobs N` は並列数。
- テストはzenz入りReleaseを基準にする。実モデルを使うテストは、モデルがなければスキップする。

テストが本人の設定や学習データを読まないよう、CTestはすべてのテストに `NSKKZIME_CONFIG` として
存在しないファイルを渡す。各テストは自分のフォルダーに `settings.ini` を書いて `NSKKZIME_CONFIG` で指定する
（`tests/isolated_settings.h`）。ユーザー辞書と辞書キャッシュはこのフォルダーに置かれる。
brokerの接続先は設定ファイルのパスで決まる。推論サーバーを分けるにはサーバーかモデルのパスも変える。

| 範囲 | 主なテスト |
|---|---|
| 入力コア | `core`, `romaji`, `azik`, `registration`, `forget`, `ddskk_contract`（DDSKKとの比較例） |
| 辞書 | `dictionary`, `compiled_dictionary`, `dictionary_cache`, `runtime_dictionary` |
| 学習 | `learning`, `user_dictionary`, `user_dictionary_cli`, `dictionary_manager`, `tsf_learning` |
| 設定 | `settings`, `settings_editor`, `settings_download`, `config_cli`, `runtime_configuration`, `tool_launcher` |
| TSF | `tsf_smoke`, `tsf_candidate_click`, `input_mode`, `mode_indicator`, `context_text`, `candidate_ui`, `tsf_romaji`, `tsf_diagnostics`, `tsf_dictionary_startup` |
| 推論 | `inference`, `inference_policy`, `tsf_inference`, `tsf_inference_policy`, `zenz_backend`, `tsf_zenz` |
| AppContainer | `app_container`（一時的なAppContainerプロファイルで実際に子プロセスを起動）, `broker_snapshot` |
| 配布 | `package`（梱包と両検証器の比較）, `native_setup`（登録は模擬。旧版・更新・復旧・解除）, `installation`（PowerShellの状態遷移）, `scoop` / `scoop_windows_powershell`（EXE起動は模擬） |

`native_setup` は一時フォルダーと模擬の登録処理でx64版の導入を検証する。
ARM64版は同じテストプログラムに `--arm64-package <展開先>` を渡し、配布用ファイルで検証する。
UACの承認、実際のIME登録、旧版からの更新、EDRでの実行は実機で確認する。

デスクトップ用のTSFテストは通常プロセスで実行する。実アプリでのキー配送や描画は「手元での確認」の検証アプリで試す。
AppContainerの起動試験では、brokerの応答が遅れたときの先行入力と、起動に失敗した子プロセスの回収を確認する。
失敗時は実行ファイル横の `container-test-*/startup.jsonl` で、段階・PID・終了コードを確認する。
同じフォルダーの `startup-*.log` には各プロセスのログがある。
brokerの記録は `diagnostics/` または `saved-diagnostics/` に残る。CIでもこれらのログをartifactに保存する。

## outの配置

`out/` はGitの管理外。直下には用途別のフォルダーだけを置く。

| フォルダー | 内容 |
|---|---|
| `build/` | CMakeのビルド先。配置を変える場合は再configureが必要 |
| `deps/` | llama.cppなどの依存ソースと取得したアーカイブ |
| `models/` | zenzモデル。IMEの設定からも参照する |
| `reference/` | DDSKKやAJIMEE-Benchなどの比較資料 |
| `huggingface/` | モデル取得時のhfキャッシュ（必要時に作成） |
| `packages/` | 明示的に作成した配布用ZIPとその展開先 |
| `reports/` | 評価・比較・ベンチマークの結果と保存する検証ログ |
| `tmp/` | 一時的な検証・導入作業。作業ごとにサブフォルダーを作る |
| `archive/` | 過去の作業ファイルの退避先 |

手動の検証ログは `out/reports/<検証名>/`、使い捨ての設定や作業ファイルは `out/tmp/<作業名>/` に置く。
`register-dev.ps1` は `tmp/` 内で梱包・展開し、導入成功時に作業フォルダーを削除する。
失敗時は調査用に残し、場所を表示する。AppContainerテストも成功時は自分の作業フォルダーを削除する。
退避した古いビルドや設定には元の絶対パスが含まれるため、そのままの再実行は想定しない。

## 手元での確認

| ツール | 用途 |
|---|---|
| `skk_trace.exe` | キー列を入力コアで再生し、未確定・確定の遷移をJSON Linesで出力（`--dict`、`--romaji`、`--input-method`、`--azik-keyboard`） |
| `ime_probe.exe` | 登録済みのIMEで標準EDIT／RichEditの入力を試す。辞書・推論・学習の状態と、遅延計測（本文なし）を表示 |
| `ime_probe_local.exe` | ビルド先のDLLを読み込む同じ検証アプリ（IMEの登録自体は必要） |
| `scripts/probe-zenz.ps1` | 一時的な設定でzenzを有効にして `ime_probe_local` を起動 |
| `nkkz-ime-server.exe --model M --convert かな [--score 候補]...` | モデル単体の生成・採点 |

隔離した設定で試すには、別の `settings.ini` を用意して `NSKKZIME_CONFIG` に絶対パスを指定し、
その環境から検証アプリを起動する。

```powershell
skk_trace.exe --dict 'C:\辞書\SKK-JISYO.L' 'Kanji<Space><Enter>'
```

## 配布用の梱包と導入

管理者のPowerShell 7で `scripts/register-dev.ps1` を実行すると、手元のReleaseを梱包して導入できる。
配布用のZIPとScoop用の定義を作る場合は、同じコミットからx64版と[ARM64版](#arm64版)をビルドする。

```powershell
$package = .\scripts\package.ps1
.\scripts\package.ps1 -Verify $package.Path
$arm = .\scripts\package.ps1 -Arm64
.\scripts\package.ps1 -Arm64 -Verify $arm.Path
.\scripts\write-scoop-manifest.ps1 -PackageArchive $package.Path -Arm64PackageArchive $arm.Path -Output out/packages/nskkzime.json
```

既定の出力は `out/packages/nskkzime-v<版番号>-windows-<x64またはarm64>.zip` と `.zip.sha256`。
版番号は `CMakeLists.txt` の `project(... VERSION ...)` で管理する。梱包時にCMakeキャッシュとバイナリーのビルド情報を照合する。
既存のZIPとチェックサムは上書きしない。別名で作成するときは `package.ps1 -Output` で指定する。
展開後の導入・更新・復旧には、同梱の `bin/nskkzime_setup.exe` を使う。[配布版の手順](PACKAGE_README.md#導入更新解除)

## ARM64版

Windows 11 ARM64向けに、ARM64XのTSF DLLとARM64の推論サーバー・brokerを組み合わせる。
32bitアプリ用のDLLは `x86/` に置く。通常版は形式9のZIPに専用セットアップEXEとScoop用のスクリプトを同梱する。

### ビルドと未登録試験

x64の開発PCでVisual Studio 2022 17.11以降を使う。MSVCのARM64・ARM64ECツールとClangCLを追加する。
推論にはzenzのtokenizer差分を適用したllama.cppを使う。[依存元とパッチ](../third_party/README.md#arm64-llamacpp-backend)

```powershell
.\scripts\prepare-zenz.ps1 -UpstreamExperimental
.\scripts\build-arm64x.ps1 -Jobs 4
.\scripts\prepare-arm64x-tests.ps1 -OutputDirectory out/tmp/arm64x-tests
```

ビルド先は `out/arm64x/Release/`。試験用の出力先には新しいフォルダーを指定し、フォルダーごと実機へコピーする。
実機の対話セッションでPowerShell 7を開き、そのフォルダーから `.\run-arm64x-tests.ps1` を実行する。
IMEを登録せずにARM64・x64・ARM64EC・x86の各ホストでDLLを読み込む。

モデルなしの[ARM64 CI](../.github/workflows/arm64.yml)は、Windows 2022でクロスビルドと梱包検査を実行する。
`CiHeadlessNoModel` で用意した成果物をWindows 11 ARMへ渡し、非UIテストと4種類のホストでのロードを検証する。

### 実機での入力と導入

一時登録試験には、nskkzimeを登録していない実機を使う。
転送したフォルダーで、同じユーザーのnative ARM64 PowerShell 7から次の順に実行する。

```powershell
.\run-arm64x-registration.ps1 -Action Plan -Name surface-01
.\run-arm64x-registration.ps1 -Action Register -Name surface-01   # 管理者権限
.\run-arm64x-input-probes.ps1 -Name surface-01 -WithZenz          # 通常権限、RDP画面を開いたまま実行
.\run-arm64x-registration.ps1 -Action Unregister -Name surface-01 # 入力試験の成否を問わず管理者権限で解除
```

中断時や解除に失敗したときは、同じユーザーの管理者権限で `-Action Recover` と同じ `-Name` を指定する。
通常版の導入・更新・復旧・解除は[配布版の手順](PACKAGE_README.md)を参照。
旧実験版（形式7）を検証する場合に限り、`.\scripts\package-arm64x.ps1` と
[実験版の手順](ARM64_PACKAGE_README.md)を使う。

2026年10月のSurface実機試験では、4種類のホストでの推論付き入力、Edgeでの手入力、実験版の導入・更新・復旧・解除を確認した。
サインイン時のbroker起動と、未登録のbrokerのスリープ復帰も確認した。
入力途中のスリープ復帰、消費電力、クリーン環境への導入は未検証。個別の試験手順と結果は[当時の検証記録](https://github.com/nekomimist/nskkzime/blob/b62e3648e343b8eaa63deec137732aada90cdcf8/docs/ARM64.md)に残している。

## 公開

GitHub Actionsは `main` へのpushとpull requestでx64版とARM64版をビルドする。両版ともx86用DLLを含む。
Windows 2022でx64版を検証する。Windows 11 ARM64でARM64版をテストし、セットアップを検査する。
両版のZIP、チェックサム、共通のScoop用定義をartifactに保存する。
CIではモデルを取得しないため、実モデルを使うテストはスキップする。

公開するときは `CMakeLists.txt` の版番号を更新してコミットし、同じ版の `v<版番号>` タグをpushする。
ビルド・テスト・検査が成功し、タグとビルドの版番号が一致した場合だけ、通常のGitHub Releaseを
作成して両版のZIPとチェックサムを添付する。モデル・SKK辞書・個人の設定・学習データは公開しない。

Scoop bucketの `nskkzime.json` は、このReleaseのZIPとチェックサムを参照する。
bucketの既存の自動更新に通常リリースを追従させる。

## 評価と比較

### zenzの品質・遅延（2026-10-06）

```powershell
.\scripts\bench-zenz.ps1 -Rounds 30 -Output out\reports\zenz-benchmark.json
git clone https://github.com/azooKey/AJIMEE-Bench.git out\reference\AJIMEE-Bench
git -C out\reference\AJIMEE-Bench checkout --detach 401666cd56d1a570c2021798b64b6da4396bfd45
python -B scripts\evaluate.py --dictionary SKK-JISYO.utf8.L --ajimee out\reference\AJIMEE-Bench\JWTD_v2\v1\evaluation_items.json --rounds 3 --stress-rounds 5 --key-rounds 1000 --output out\reports\evaluation-new
```

- Ryzen 9 7950X3Dの4スレッドで計測。5候補の生成はp50 45ms／p95 70ms、3候補の採点はp50 27ms／p95 29ms。
  OSのファイルキャッシュがある状態で、サーバー起動からhelloまで約62ms。
- AJIMEE-Bench 200例（左文脈あり）: 生成の第一候補が173例で正解、IMEの候補統合規則まで適用すると145例。
- 自作の診断28例: 辞書候補の採点で第一候補の正解が11例から27例へ（文脈なしでは10例に悪化）。
- 128文字以上の長い読みの生成は失敗するか、内容が欠ける。
- 評価スクリプトにはPython 3.11以上（標準ライブラリのみ）が必要。結果は既定で `out/reports/` に出力し、本文を含むのでリポジトリには入れない。

### DDSKKとの比較

[DDSKKとの比較例](../tests/fixtures/ddskk-comparison.json)には、SKK標準とAZIKのキー列ごとに両IMEの期待値を記録している。
比較にはGNU Emacs 30.2とDDSKK `e8bf68b` を使う。操作上の違いは[使い方と仕様](USAGE.md#ddskkとの違い)を参照。
CTestの `ddskk_contract` はnskkzime側の結果だけを検証する。DDSKK側を実行し直すには次を使う。

```powershell
git clone https://github.com/skk-dev/ddskk.git out\reference\ddskk
git -C out\reference\ddskk checkout e8bf68b27021c29781dbfa6a8ef7b770565bdb5b
.\scripts\compare-ddskk.ps1 -Emacs <emacs.exeのパス>
```

### 入力の遅延

`ime_probe.exe` の「遅延計測（本文なし）」で、TSFのキー処理と候補の描画までのp50/p95を表示できる。
OSのキー配送や画面への表示までは含まない。RichEditでの試行ではキー処理のp95が約16msで、
目標の5msには届いていない（大半はホスト側の本文編集）。
