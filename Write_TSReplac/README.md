# Write_TSReplac

EDCBのWriteプラグイン。受信した188バイトTSを外部のtsreplaceへ渡し、映像を再エンコードしたTSを保存します。音声・字幕などの保持処理はtsreplace側が担当します。フォルダー・DLL名は指定どおり `Write_TSReplac` です。

## 構成

```text
EDCB AddTSBuff -> 上限付き入力キュー -> 送信スレッド -> tsreplace stdin
                                                    |-> encoder
保存ファイル <- 受信スレッド <- tsreplace stdout <-----|
録画別ログ   <- ログスレッド <- tsreplace stderr
```

プラグイン自体はEDCBのCommonコードやFFmpegライブラリへのリンクが不要です。各録画インスタンスは独立したプロセス・キュー・ファイルを持ちます。

このブランチではtsreplace本体の自然EOF処理も修正しています。内部エンコーダ使用時に遅延映像パケットを最後まで排出する変更です。公式0.23では8秒の試験入力240フレームに対して238フレームとなるケースを確認したため、録画末尾を保持するには、このブランチからビルドしたtsreplaceを使用してください。明示的なカットリストの出力境界は従来の扱いを維持します。

## ビルド

Windows / Visual Studio C++ / CMake / Windows SDKが必要です。

```powershell
.\Write_TSReplac\build.ps1 -Architecture x64
.\Write_TSReplac\build.ps1 -Architecture x86
```

出力は `Write_TSReplac/build/<architecture>/Release/Write_TSReplac.dll`。EDCBを動かすプロセスとDLLのビット数を合わせてください。子プロセスのtsreplaceやエンコーダは別のビット数でも起動できます。

## 導入

1. DLLをEDCBの `Write` フォルダーへコピーします。
2. `Write_TSReplac.ini.example` をDLLと同じ場所に `Write_TSReplac.ini` としてコピーします。
3. `TsreplacePath` と `EncoderPath` を使用する実行ファイルに合わせます。相対パスはDLLのあるフォルダーが基準です。パス値そのものに引用符は付けません。日本語パス・空白に対応しています。
4. tsreplaceが必要とする配布物のDLLも、tsreplace.exeと同じ場所に配置します。
5. EDCBの録画設定から、このWriteプラグインを選択します。

日本語などを含む実行ファイルパスをINIへ記載する場合は、INIをUTF-16 LE（BOM付き）で保存してください。WindowsのINI APIはUTF-8の日本語設定値を正しく読み取れません。設定ボタンから新規作成するINIはUTF-16 LEです。

既定値はQSVEncCのH.264/インタレ解除です。GPU・ドライバが対応していることを別途確認してください。設定ボタンはINIをメモ帳で開きます。INIがないときは基本項目を生成します。設定はStartSaveごとに読み込み、進行中の録画には反映しません。

```ini
[SET]
TsreplacePath=F:\VTemp\claude\tsreplace\runtime\tsreplace.exe
TsreplaceOptions=
EncoderPath=F:\Tools\QSVEnc\QSVEncC64.exe
EncoderOptions=-i - --input-format mpegts --tff --vpp-deinterlace normal -c h264 --icq 23 --gop-len 90 --output-format mpegts -o -
QueueMiB=64
StopTimeoutSec=60
```

`TsreplaceOptions` は `--service 101` や `--remove-typed` などに使用できます。映像以外の保存内容にも影響するので、削除系オプションは意図して設定してください。`-i/-o/-r/-e` とその長い形式はプラグインが管理するため指定できません。引数はシェルを介さずCreateProcessへ渡します。

CPUによるFFmpegの設定例（再生互換性と処理速度は実ファイルで確認してください）:

```ini
EncoderPath=F:\Tools\ffmpeg.exe
EncoderOptions=-y -f mpegts -i - -copyts -start_at_zero -map 0:v:0 -vf yadif -an -c:v libx264 -preset veryfast -crf 23 -g 90 -f mpegts -
```

## 録画の契約と障害時の動作

- `AddTSBuff` の `writeSize` はプラグインが受け取った元TSのバイト数です。通常時は入力をコピーしてすぐ返し、エンコード完了を待ちません。圧縮後のサイズとは異なります。
- `QueueMiB` は1〜1024 MiB、既定64 MiB。送信中の1ブロックも含めて制限し、満杯時に追加データを受け取りません。tsreplace/エンコーダ内部のメモリはこの上限に含みません。
- `StopSave` はキューを送り切ってstdinを閉じ、エンコーダが遅延出力した末尾まで回収します。終了コード、出力が空でないこと、188バイトの倍数であること、書込・フラッシュ結果を確認します。TS内容全体の妥当性を解析するものではありません。
- `StopTimeoutSec` は1〜600秒、既定60秒。終了処理全体の期限です。時間切れや障害時はJob Objectでtsreplaceとその子プロセスを終了し、ブロックしたパイプI/Oをキャンセルします。
- ログは `<保存パス>.tsreplace.log`。終了失敗時には `<保存パス>.failed.txt` も生成し、StopSaveはFALSEを返します。既存の部分TSは残します。ログ自体の保存失敗時も成功扱いしません。
- **非同期受信済みの元TSをディスクへ退避していません。障害時に、すでに受け取ったデータを無欠損で復旧することはできません。** EDCBが代替保存先で再Startした場合は、新しいエンコーダで独立したTSを開始します。旧録画との連続性は保証しません。圧縮後ファイルへ元TSを継ぎ足すフォールバックは行いません。
- `createSize` による元TSサイズの事前確保は行いません。EDCB本体の空き容量判定や録画サイズ表示は元TS基準のままであり、プラグインだけでは変更できません。
- 出力は録画開始より遅れます。追っかけ再生は利用環境で要確認です。ファイル名の重複は `-(1)` などを付けて回避します。上書き指定時は対象ファイルを切り詰めます。
- サービスIDはWrite APIから渡されません。全サービスTSでは `--service` を明示するか、EDCB側で対象サービスに絞ってください。復号が必要な放送はEDCB側で処理してください。
- DLLをアンロードする前に全インスタンスをDeleteCtrlしてください。通常のEDCB利用ではその手順になります。

## 検証

`build.ps1` はテスト用子プロセスを使い、x86/x64それぞれでABI・序数、並行録画、重複名、日本語パス、入力バイト数、EOF後の末尾排出、大量stderr、再Start/上書き、キュー上限、パイプ停止時のタイムアウト、異常終了、出力長不正、設定不正を確認します。外部ランタイムやGPUは不要です。

tsreplace本体のEOF回帰試験は `scripts/test_internal_encoder_eof.py`。FFmpegで8秒の試験TSを生成し、ファイル入力と標準入力の両方で、映像240フレームのPTS一致・音声2PIDのTSパケット完全一致・デコードを確認します。実行にはFFmpegのlibx264が必要です。

```powershell
python scripts/test_internal_encoder_eof.py --tsreplace _build/x64/Release/tsreplace.exe --ffmpeg F:\Tools\ffmpeg.exe --plugin-tests Write_TSReplac/build/x64/Release/plugin_tests.exe --plugin Write_TSReplac/build/x64/Release/Write_TSReplac.dll
```

`--plugin-tests` と `--plugin` を指定すると、テスト用DLLコピーを使い、8秒かけてプラグインへ入力する試験も実行します。

実際のtsreplaceを使う再現用の実行形式もテストEXEに含まれます（入力は8秒・サービスID101のテストTSを想定。指定DLL横のINIを書き換えるため、テスト用コピーを使用してください）:

```text
plugin_tests.exe --real <テスト用DLL> <tsreplace.exe> <ffmpeg.exe> <入力TS> <出力TS>
```

本番導入前は通常録画を並行保存して比較してください。実放送の長時間録画、複数GPUセッション、字幕・データ放送、番組切替・解像度変更、実際のディスク満杯、TVTest/TvtPlayの追っかけ再生は別途検証が必要です。tsreplace本体にも解像度変更などの制約があります。

## ライセンス

本ディレクトリはMIT License。tsreplace、使用するエンコーダ、FFmpeg配布物はそれぞれのライセンスに従います。プラグイン配布ZIPに外部実行ファイルは同梱しません。
