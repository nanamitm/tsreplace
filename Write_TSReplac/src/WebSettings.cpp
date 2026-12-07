// EDCB on Linux has no settings dialog. Its WebUI finds this description in the plugin file itself;
// the format is documented in EDCB's Readme_Mod.txt. Line breaks are only allowed after "],".
// Keep the keys, defaults and limits the same as in Common.h.
extern const char webSettings[];
__attribute__((used, section(".embed"))) const char webSettings[] =
R"json([["setting-59c4d329-ba81-4054-9f4d-d1900653338a","tsreplace 映像圧縮TS出力 PlugIn",0],
[0,"SET","BuiltinEncoder","内蔵エンコーダ (auto=NVENC・AMF・VAAPI・CPUの順に選択 / nvenc=NVIDIAのみ / amf=AMD AMFのみ / vaapi=VAAPIのみ / cpu=CPUのみ)","auto"],
[0,"SET","VaapiDevice","VAAPIのデバイス(空欄=自動、例: /dev/dri/renderD128)",""],
[0,"SET","BuiltinBitrateKbps","映像ビットレート(kbit/s)",4000,100,50000],
[0,"SET","BuiltinGop","キーフレーム間隔(フレーム数)",60,1,600],
[0,"SET","BuiltinThreads","スレッド数(0=自動)",0,0,16],
[0,"SET","PassthroughNonMpeg2","MPEG-2以外の映像は再エンコードせずに保存する",true],
[0,"SET","SaveDataBroadcast","データ放送も保存する",true],
[0,"SET","TsreplaceOptions","tsreplaceの追加オプション",""],
[0,"SET","EncoderPath","外部エンコーダの絶対パス(空欄なら内蔵エンコーダを使用)",""],
[16,"SET","EncoderOptions","外部エンコーダの引数",""],
[0,"SET","QueueMiB","入力キューの上限(MiB)",64,16,1024],
[0,"SET","StopTimeoutSec","録画終了後の処理の制限時間(秒)",60,1,600],
[0,"SET","WriteStateFile","録画状態ファイル(.state.txt)を出力する",false],
[""]])json";
