# Write_TSReplac

EDCB Write API対応のTS圧縮プラグインです。TVTestのEDCB Writeプラグイン対応機能からも使用できます。受信TSの映像を再エンコードし、音声・字幕などはtsreplace本体の処理で保持します。

以下はWindows版の説明です。Linux版EDCBで使用する場合は「[Linux版](#linux版)」も参照してください。

## 構成

```text
TVTest / EDCB
  Write_TSReplac.dll   … Write API、録画ごとのIPC
      TSReplacHost.exe … 内蔵/外部エンコーダ、tsreplace処理、TSファイル出力
```

DLLはエンコード処理を持ちません。録画ごとに起動するHostにFFmpeg/OpenH264とtsreplace本体を静的リンクしています。**内蔵エンコーダでは、tsreplace.exe、ffmpeg.exe、QSVEncC、FFmpeg DLLは不要です。** 外部エンコーダを設定した場合だけ、その実行ファイルと依存ファイルが別途必要です。

元TSと内蔵エンコーダ入力には、それぞれ上限付きキューを設けています。映像差し替え用TSはHost内の名前付きパイプでtsreplaceコアへ渡します。外部エンコーダ経路ではコアが外部プロセスを管理します。両経路ともDLLからは同じ開始・データ転送・入力終了のIPCを使用します。

コアは既存CLIと共通のソースを`tsreplace_core`静的ライブラリとしてビルドします。CLIのエントリーポイントは除外し、入出力ストリームを明示的に渡すため、Host全体の標準入出力を差し替えません。単体CLIも同じ静的FFmpegを使用します。`build-cli.ps1`、従来のVisual Studioソリューション、プラグインのCMakeビルドから`tsreplace.exe`を生成できます。

## 導入と設定

1. `Write_TSReplac.dll`、`TSReplacHost.exe`、`Write_TSReplac.ini`を同じ場所へ配置します。EDCBでは通常`Write`フォルダーです。
2. DLLは呼び出し元と同じビット数を使用します。
3. 録画設定でWrite_TSReplacを選択します。TVTest本体やLibISDBへの変更は不要です。

```ini
[SET]
HostPath=TSReplacHost.exe
TsreplaceOptions=
EncoderPath=
EncoderOptions=
BuiltinEncoder=auto
BuiltinBitrateKbps=4000
BuiltinGop=60
BuiltinThreads=0
PassthroughNonMpeg2=1
SaveDataBroadcast=1
QueueMiB=64
StopTimeoutSec=60
WriteStateFile=0
DarkMode=2
```

`HostPath`と`EncoderPath`の相対パスはINIのあるフォルダーが基準です。パス値自体を引用符で囲まないでください。日本語を含む設定はUTF-16 LE（BOM付き）で保存します。設定ボタンで専用のGUIを開きます。内蔵／外部エンコーダの選択、EXEの参照、MPEG-2以外の映像の扱い、データ放送の保存の有無、各数値・引数・状態ファイル出力を編集できます。「OK」で保存し、「キャンセル」では変更しません。「既定値に戻す」も「OK」を押すまでは保存しません。数値範囲やEXEパスを検証し、既存のコメント・未対応キー・別セクションを保持してUTF-16 LEのINIへ保存します。設定は録画開始時に読み込みます。旧`TsreplacePath`は使用しません。

画面右上の「表示」から「Windowsに合わせる／ライト／ダーク」を選べます。選択すると画面上で即時に切り替わり、「OK」で保存します。`DarkMode`はwwwcと同じ値（0=ライト、1=ダーク、2=Windowsに合わせる）で、既定は2です。Windows設定の変更にも追従し、ハイコントラスト時はシステム配色を優先します。

wwwcと同じ`darkmodelib`をDLLへ静的リンクし、タイトルバー、入力欄、ボタン、チェックボックス、メッセージボックスなどを配色します。テーマの適用は設定画面とその所有ダイアログに限定します。TVTest/EDCB全体の表示モードやWindows設定は変更しません。共通コントロールv6の有効化も設定画面の呼び出し中だけ行います。参照先のシェル部品はWindows側のテーマ設定にも依存します。

`EncoderPath`が空なら、内蔵FFmpegでデコード・必要に応じたyadifインタレ解除を行い、H.264へ圧縮します。圧縮には既定でNVENC（NVIDIA GPU）、AMF（AMD GPU・APU）、QSV（Intel GPU）を使い、いずれも使えなければOpenH264（CPU）を使います。`BuiltinEncoder`で固定もできます。目標映像ビットレートは既定4,000 kbit/s、GOP60、フレームスキップは無効です。出力は8bit YUV420Pプログレッシブです。`BuiltinThreads=0`はデコード・フィルター・エンコードの各段にCPUに応じて最大8スレッドを設定します。明示指定は最大16です。エンコードは画面を最大4分割して並列に処理します（`BuiltinThreads=1`では分割しません）。OpenH264で実時間に間に合うかどうかはCPUと映像によります。間に合わない場合は入力キューが満杯になり録画が失敗するため、NVENC・AMF・QSVのいずれかが使えるPCで録画するか、`EncoderPath`でハードウェアエンコーダを使用してください。

`BuiltinEncoder`の値は次の5つです。GUIでは「処理方式」で選びます。

| 値 | 動作 |
| --- | --- |
| `auto`（既定） | NVENC、AMF、QSV、OpenH264の順に試し、最初に使えたものを使用 |
| `nvenc` | NVENCだけを使用。使えなければ録画は失敗 |
| `amf` | AMFだけを使用。使えなければ録画は失敗 |
| `qsv` | QSVだけを使用。使えなければ録画は失敗 |
| `cpu` | OpenH264を使用 |

値がない場合や上記以外の値は`auto`として扱います。どのPCでも同じエンコーダにしたい場合は`cpu`を指定してください。

- NVENCには対応するNVIDIA GPU、AMFにはH.264エンコード機能を持つAMDのGPUまたはAPU、QSVにはIntelの内蔵GPU・Arcと、それぞれ組み込んだFFmpegが必要とする版以降のドライバーが必要です。ドライバーのDLLは使用時に読み込むため、GPUのないPCでも同じHostが動作します。QSVはoneVPLのディスパッチャーをHostへ静的リンクし、実行時にIntelのドライバーが提供するランタイムを使います。NVIDIAなど別のGPUと併用しているPCでも、Intel GPUが有効であれば使えます。
- `auto`の切り替えは、録画開始時にGPUのエンコーダを使えなかった場合（GPUなし、ドライバーが古い、同時エンコード数の上限、対応外の映像サイズなど）だけです。開始時に灰色の画像を4フレーム試しに圧縮し、結果が返ることまで確認します。それまでの入力はキューに残るため、映像は失われません。録画の途中でGPUのエンコーダが失敗した場合は切り替えず、録画は失敗になります。
- 実際に使ったエンコーダと切り替えの理由は`.tsreplace.log`に、FFmpegの詳しいエラーは`.core.log`に記録します。
- NVENC・AMF・QSVが担当するのは圧縮だけです。デコードとインタレ解除はCPUで行います。`BuiltinThreads`はその2つに適用されます。
- `BuiltinBitrateKbps`は平均の目標値です。NVENC・AMF・QSVでは瞬間的に最大2倍まで使います。
- 色情報（原色・伝達特性・マトリクス）は、どのエンコーダでも入力映像の記述を引き継ぎます。

QSVEncCを使用する例:

```ini
EncoderPath=F:\Tools\QSVEnc\QSVEncC64.exe
EncoderOptions=-i - --input-format mpegts --tff --vpp-deinterlace normal -c h264 --icq 23 --gop-len 90 --output-format mpegts -o -
```

外部FFmpegを使用する例:

```ini
EncoderPath=F:\Tools\ffmpeg.exe
EncoderOptions=-y -f mpegts -i - -copyts -start_at_zero -map 0:v:0 -vf yadif -an -c:v libx264 -preset veryfast -crf 23 -g 90 -f mpegts -
```

`EncoderOptions`が空または未設定なら、上記のQSVEncC用の引数を使用します。他のエンコーダでは必ず指定してください。INIを直接編集する場合、値全体が引用符で始まり同じ引用符で終わるとWindowsが外側の1組を取り除くため、値全体をもう1組の`"`で囲んでください。GUIでの保存時は自動で処理します。

指定した外部エンコーダが存在しなければ開始に失敗します。内蔵経路への自動切り替えは行いません。

`TsreplaceOptions`は`--service 101`などの処理設定に使用します。`-i/-o/-r/-e`と長い形式はプラグインが管理するため指定できません。Hostでは長い形式と`-s`を使用できます。内蔵経路では`--cut-list`、`--replace-delay`、`--end-at-replace-eof`を指定できません。HDR/10bitの階調変換は対象外です。

### データ放送

データ放送（PMTのstream typeが`0x0D`のPID）は、既定（`SaveDataBroadcast=1`）ではそのまま保存します。`SaveDataBroadcast=0`にするか、GUIの「データ放送も保存する」を外すと、パケットとPMTの項目を取り除きます。映像・音声・字幕・番組情報は残ります。パススルーでも有効です。

`TsreplaceOptions`に`--remove-typed`または`--no-remove-typed`があれば、そちらを優先します。GUIで設定を開くと、この2つの引数はチェックボックスへ移され、保存時に引数から取り除かれます。

### MPEG-2以外の映像（パススルー）

入力の映像がMPEG-2のときだけ再エンコードします。H.264やHEVCなど、それ以外の映像は既定（`PassthroughNonMpeg2=1`）で再エンコードせず、映像も音声もそのまま保存します。この場合は容量は減りません。内蔵・外部のどちらのエンコーダを選んでいても同じで、エンコーダは起動しません。

- 映像の種類は、録画開始後に最初に受信したPMTで1回だけ判定し、結果を`.tsreplace.log`に記録します。録画の途中で種類が変わっても切り替えません。
- `QueueMiB`の半分まで受信してもPMTが見つからない場合は、録画を失わないようにパススルーで保存します。
- パススルーでも`--service`によるサービスの選択とデータ放送の除去は有効です。`--cut-list`、`--replace-delay`、`--end-at-replace-eof`は無視し、ログに`WARNING`を記録します。
- `PassthroughNonMpeg2=0`にすると、従来どおり入力の種類にかかわらず再エンコードします。出力のPMTには、再エンコード後の映像の種類を記録します（単体CLIも同じ）。

### 壊れた入力

内蔵経路は受信不良などで壊れた入力があっても録画を続けます。

- 壊れたPAT/PMTは使わず、直前の正しい内容を使い続けます（単体CLIも同じ）。
- デコードできないデータは読み飛ばし、`.tsreplace.log`に`WARNING`を記録します（デコード異常・フレーム破棄それぞれ最大20件と、最後に集計）。
- 途中で解像度やアスペクト比が変わった場合は、最初の映像サイズに合わせて拡大縮小し、比率が異なれば黒帯を付けます。
- PTSが戻ったフレームは、元の時刻に追いつくまで出力しません。音声・字幕は保存します。PTSが1秒を超えて進んだ場合は、次のフレームで確認できてから受け入れます。
- タイムスタンプの異常で約5秒分を超える映像を捨てた場合は、ファイルを最後まで保存したうえで、ログに`INCOMPLETE`、録画状態に`FAILED`を記録し、`.failed.txt`を作成します。

## 停止と保存完了

**StopSaveの成功は「入力終了をHostが受け付けた」ことを示します。ファイルの保存完了を意味しません。** EDCB Write APIには非同期の保存完了通知がないため、録画終了イベントの直後にファイルを利用する後処理では、`WriteStateFile=1`を設定し、下記の待機コマンドを使用してください。

- `AddTSBuff`はデータをHostのキューへコピーした応答を受けてから、元TSの受け付けバイト数を返します。DLLに未転送データを残しません。圧縮後のサイズとは異なります。
- `StopSave`はHostのキューを入力終了にした応答まで待ちます。残りのエンコードやファイル確定は待ちません。IPC異常時の通信待ちには10秒の制限があります。
- `DeleteCtrl`も入力終了を通知します。DLLの解放やTVTest/EDCB終了後も、入力終了を受け付けたHostは保存完了まで動作します。
- 同じコントロールで次の録画を開始できます。前の録画のHostは独立して残りの処理を進めます。
- Hostはファイル確定後に終了します。外部エンコーダなどの子プロセスはHost所有のJobで管理し、Host終了時に残留させません。
- `QueueMiB`は16〜1024 MiB、既定64 MiB。16未満の設定は16として扱います。元TS送信側と内蔵デコード側にそれぞれ適用し、元データは共有します。コア内部キューやFFmpegのメモリは別です。満杯時には追加を拒否して失敗を記録します。
- `StopTimeoutSec`はHostが終了処理を行う制限時間です（1〜600秒、既定60秒）。時間超過はHost側で失敗として記録し、Hostと子プロセスを終了します。
- 明示的な入力終了前にクライアントが切断・異常終了した場合も、受信済みデータの保存を試みますが、録画状態は失敗とします。

`WriteStateFile`は既定0（無効）です。未設定の旧INIでも状態ファイルを作成しません。`1`で有効にすると、録画・保存完了の状態ファイルを作成します。設定は録画開始時に確定し、進行中のHostでは変更しません。

録画ファイルに次の付随ファイルを作成します。

| ファイル | 内容 |
| --- | --- |
| `<録画名>.state.txt` | `WriteStateFile=1`の場合のみ。`RECORDING` / `FINALIZING` / `COMPLETED` / `FAILED`、次の行にHost PID |
| `<録画名>.tsreplace.log` | キュー、受け付け数、出力数、終了処理の各待ち時間 |
| `<録画名>.core.log` | tsreplace処理本体と外部エンコーダのログ |
| `<録画名>.failed.txt` | 保存失敗の印。異常終了では作成できない場合があるため、状態出力が有効なら状態照会も使用 |

状態ファイルの出力を有効にした場合は、一時ファイルから置換して更新します。他のプログラムが開いていて置換できなければ、再試行した後に直接書き換えます。更新できなくても録画の保存は続けます。無効時に同じ録画名の古い状態ファイルが存在した場合は、新しいTSに対する保存完了と誤認されないよう開始時に削除します。ログ2種類と失敗時の`.failed.txt`はこの設定にかかわらず従来どおり出力します。`COMPLETED`への更新はTSファイルのフラッシュとクローズ後です。失敗した場合、受け付け済みのデータを再生して録画し直す仕組みはありません。

後処理からの待機例（録画前に`Write_TSReplac.ini`の`[SET]`へ`WriteStateFile=1`を設定）:

```powershell
& '.\TSReplacHost.exe' --wait 'F:\VTemp\録画.ts' --timeout 600
if ($LASTEXITCODE -eq 0) { # ファイル保存完了。ここで後処理を実行 }
```

待機コマンドの終了コードは成功0、保存失敗または処理中Hostの消失1、待機時間超過2、引数不正3、状態ファイル出力が無効の場合5です。無効時は待機せず、`WriteStateFile=1`が必要なことを標準エラーに表示します。既定ではHostと同じフォルダーの`Write_TSReplac.ini`を参照します。INIを別の場所に置く場合は`--ini "<INIのパス>"`を指定してください。保存完了前はTSが増加することがあります。状態ファイルは保持します。

## ビルドと検証

Windows、Visual Studio C++、CMake、Windows SDKが必要です。

```powershell
.\Write_TSReplac\prepare-ffmpeg.ps1 -Architecture x64 -VcpkgRoot C:\vcpkg
.\Write_TSReplac\build.ps1 -Architecture x64
```

`-Architecture x86`も用意しています。静的ライブラリは`work/vcpkg-installed/<architecture>-windows-static`です。別の場所は`-FFmpegRoot`で指定できます。FFmpegの`core,avcodec,avformat,avfilter,swscale,openh264,nvcodec,amf,qsv`を使用し、GPL/nonfree/x264は有効にしません。

出力は`Write_TSReplac/build/<architecture>/Release/`のDLL、Host.exe、単体CLIのtsreplace.exeです。CMakeはバージョンヘッダーのフォールバックも生成するため、上流の事前ビルドスクリプトは不要です。

CTestは実際のDLL/Hostを使い、ABI、並列コントロール、ファイル名重複、日本語パス、停止後の再開始、DeleteCtrl、DLL解放、非同期失敗、設定エラー、状態ファイルの既定無効・明示無効・明示有効、状態ファイルを他のプログラムが開いている場合の保存継続、無効時の待機拒否を確認します。

実TSを生成した検証は次で実行します。ここで指定するFFmpeg.exeはテスト入力生成・検証用であり、内蔵経路の実行には使用しません。PythonはDLLと同じビット数を使用してください。

```powershell
python scripts/test_recording_host.py --plugin <Write_TSReplac.dll> --host <TSReplacHost.exe> --ffmpeg <検証用ffmpeg.exe>
```

プログレッシブ/インタレース入力各240フレームのPTS、音声2PIDのTSバイト一致、全体デコード、並列録画、停止と次の録画、DLL解放・呼び出し元終了後の完了、外部エンコーダ、終了タイムアウトに加え、データ破損・PTSの逆行・解像度変更を含む入力でも保存が続くこと、H.264/HEVC入力がパススルーで元のTSとバイト一致すること、パススルー無効時に正しく再エンコードされること、データ放送の保存・除去を切り替えられること、1440×1080インタレースのMPEG-2を実時間より速く圧縮できることを確認します（検証用FFmpegにlibx264とlibx265が必要です）。GPUを隠した状態での`auto`の切り替えも確認し、NVENC・AMF・QSVが使えるPCではその出力も検証します。実放送での長時間録画、放送途中の構成変更、GPU外部エンコーダの実機動作は別途確認が必要です。

## Linux版

Linux版EDCBの出力プラグインとしても使用できます。圧縮にはNVIDIAのGPU（NVENC）か、IntelなどのGPU（VAAPI）を使い、どちらも使えなければCPUを使います。録画処理・設定項目・付随ファイルはWindows版と同じで、この章には違いだけを記載します。

### ビルドと導入

FFmpegは静的リンクせず、ディストリビューションのライブラリを使用します。Ubuntu 24.04・Debianの例:

```bash
sudo apt install g++ cmake pkg-config libavcodec-dev libavformat-dev libavfilter-dev libswscale-dev libavutil-dev
cmake -S Write_TSReplac -B Write_TSReplac/build/linux -DCMAKE_BUILD_TYPE=Release
cmake --build Write_TSReplac/build/linux -j
ctest --test-dir Write_TSReplac/build/linux --output-on-failure
sudo cmake --install Write_TSReplac/build/linux
```

`Write_TSReplac.so`と`TSReplacHost`を`/usr/local/lib/edcb`へ配置します。EDCBを別の場所にインストールした場合は、`cmake`に`-DEDCB_LIB_ROOT=<プラグインの場所>`と`-DEDCB_INI_ROOT=<設定の場所>`を指定してください。導入後、EDCBの録画設定の出力プラグインで`Write_TSReplac.so`を選択します。FFmpegのバージョンが変わるOSの更新後は、ビルドし直してください。

NVENCにはNVIDIAの公式ドライバー（`libnvidia-encode.so.1`を含むもの）が必要です。EDCBを実行するユーザーから使えることは、次のコマンドで確認できます。

```bash
ffmpeg -f lavfi -i testsrc2=size=1440x1080:rate=30 -t 2 -pix_fmt yuv420p -c:v h264_nvenc -f null -
```

IntelのGPU（N100・N150などの内蔵GPUを含む）はVAAPIで使用します。Debianでは`intel-media-va-driver`か`intel-media-va-driver-non-free`が必要です。`h264_vaapi`に対応したドライバーがあればAMDのGPUでも動作する見込みですが、確認していません。EDCBを実行するユーザーから使えることは、次のコマンドで確認できます。

```bash
ffmpeg -vaapi_device /dev/dri/renderD128 -f lavfi -i testsrc2=size=1440x1080:rate=30 -t 2 -vf format=nv12,hwupload -c:v h264_vaapi -b:v 4M -maxrate 8M -f null -
```

- `/dev/dri/renderD128`を開くには、通常`render`グループへの所属が必要です（例: `sudo usermod -aG render <ユーザー>`の後、EDCBを再起動）。権限がなければ`.tsreplace.log`に`Permission denied`と記録します。
- ProxmoxのLXCコンテナーで使う場合は、ホストの`/dev/dri/renderD128`をコンテナーへ渡し（例: `pct set <ID> --dev0 /dev/dri/renderD128,gid=<コンテナー内のrenderのGID>`）、VAAPIのドライバーはコンテナー内に導入します。仮想マシンの場合はGPUのパススルーが必要です。

CPUでの圧縮には、FFmpegにlibx264があればlibx264（UbuntuとDebianはこちら）、OpenH264があればOpenH264を使用します。両方あればOpenH264を優先します。

### 設定

設定ファイルは`/var/local/edcb/Write_TSReplac.so.ini`（UTF-8）です。なければ全項目を既定値で使用します。設定画面はなく、EDCBのWebUI（legacy）の「出力PlugIn設定」から変更できます（`legacy/util.lua`の`ALLOW_SETTING`で設定の変更を許可している場合）。テキストエディターでも編集できます。

```ini
[SET]
BuiltinEncoder=auto
BuiltinBitrateKbps=4000
```

- `HostPath`と`EncoderPath`の相対パスは、INIではなく`Write_TSReplac.so`のあるフォルダーが基準です。`HostPath`の既定は`TSReplacHost`です。
- `EncoderOptions`と`TsreplaceOptions`の引用符は、シェルと同じ規則（`'…'`、`"…"`、`\`）で解釈します。変数やワイルドカードは展開しません。
- `BuiltinEncoder`では`vaapi`（VAAPIだけを使用。使えなければ録画は失敗）も指定できます。`auto`はNVENC、AMF、VAAPI、CPUの順に試します。VAAPIもNVENCと同じく圧縮だけを担当し、瞬間的に`BuiltinBitrateKbps`の最大2倍まで使います。`qsv`はWindows版だけの値で、Linux版では`auto`として扱います（IntelのGPUはVAAPIで使います）。
- `VaapiDevice`は、VAAPIで使うデバイス（例: `/dev/dri/renderD128`）です。空（既定）なら`/dev/dri/renderD128`から順に試し、最初に圧縮できたものを使います。GPUが複数あるPCで固定したい場合に指定してください。
- `DarkMode`はありません。`BuiltinEncoder=amf`は、AMFを組み込んだFFmpegでなければ録画に失敗します。
- 環境変数`WRITE_TSREPLAC_INI`で、別のINIを指定できます（動作確認用）。

### 動作の違い

- HostはEDCBのプロセスから切り離して動作し、`EpgDataCap_Bon`の終了後も保存を続けます。ただしsystemdのサービスとしては同じグループに属します。サービスの停止時は`SIGTERM`では中断せず、録画の終了を受けて残りを処理しますが、ユニットファイルの`TimeoutStopSec`を過ぎるとsystemdに強制終了され、`.failed.txt`も作成されません。`StopTimeoutSec`より長い値にしてください。
- 録画中のファイルはEDCB本体と同じ方法（`flock`）でロックします。上書きを指定しても、他の録画が書き込み中のファイルは上書きせず、`-(1)`などを付けた名前で保存します。
- ファイル名の上限は255バイト（日本語で約85文字）です。録画名が長く、`.tsreplace.log`などを付けると上限を超える場合は、付随ファイルの名前だけを`<録画名の先頭>~<8桁の16進数>.tsreplace.log`のように短縮します。`--wait`には録画ファイルの名前をそのまま指定してください。

後処理からの待機例（`WriteStateFile=1`を設定。録画後実行batのシェルスクリプトなど）:

```bash
if /usr/local/lib/edcb/TSReplacHost --wait "$FilePath" --timeout 600; then
  : # ファイル保存完了。ここで後処理を実行
fi
```

`--wait`の終了コードはWindows版と同じで、既定では`/var/local/edcb/Write_TSReplac.so.ini`を参照します。

### 検証

CTestは実際の`.so`とHostを使い、EDCBと同じ方法での読み込み、INIの形式、最長のファイル名、ロック、並列録画、Hostの切り離しとシグナル、Hostが失われた場合の検出を確認します。実TSを生成した検証はWindows版と同じスクリプトです（`ffmpeg`コマンドが別途必要）。

```bash
python3 scripts/test_recording_host.py --plugin Write_TSReplac/build/linux/Write_TSReplac.so --host Write_TSReplac/build/linux/TSReplacHost --ffmpeg "$(command -v ffmpeg)"
```

WSL2のUbuntu 24.04（FFmpeg 6.1、NVIDIA RTX A4000）と、Debian 13（Proxmox VEのホスト、FFmpeg 7.1、Intel N150のVAAPI）で、上記と実放送TSの圧縮を確認しています。N150では、1440×1080インタレースの放送をVAAPIで実時間の約6.5倍、CPU（libx264）で約1.5倍の速さで圧縮できました。LXCコンテナーや仮想マシンでのVAAPI、チューナーを使ったLinux版EDCBでの録画、systemdのサービスとしての動作、長時間録画は別途確認が必要です。

## ライセンス

本プラグインとtsreplace本体はMIT、FFmpegはLGPL-2.1-or-later、OpenH264はBSD-2-Clause、NVENC用のヘッダー（nv-codec-headers）とAMFのヘッダー、QSV用のoneVPLディスパッチャー（libvpl）はMITです。GUIのdarkmodelibはMPL-2.0（一部MIT）で、対応ソース・変更点・各ライセンスを`third_party/darkmodelib`に収録しています。Linux版はFFmpegを同梱せず、各環境のライブラリとそのライセンスに従います。Windows版の静的リンクしたHostを配布する際は対応ソースと再リンク手順、各ライセンスを同梱・提供してください。`package_sources.py`はアプリケーションソース、FFmpeg/OpenH264/libvplソース、vcpkgポートと再ビルド手順をまとめます。
