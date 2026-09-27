//----------------------------------------------------------------------------------
//	色設定パレットをカラーヒストリーとして運用するプラグイン for AviUtl ExEdit2
//
//	概要:
//		「history」という名前(設定で変更可)のパレットを専用領域として使い、
//		オブジェクトの色設定項目に使われた色を自動的に先頭へ積み上げていく。
//		AviUtl2側のプリセット名(ラベル)が付いたスロットは更新対象から除外する。
//
//	v1.3 By teruyoshi
//----------------------------------------------------------------------------------
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <string>
#include <sstream>
#include <vector>
#include <map>
#include <array>
#include <algorithm>
#include <chrono>
#include <optional>

#include "plugin2.h"
#include "logger2.h"
#include "config2.h"

#define WINDOW_CLASS_NAME     L"PaletteHistoryWindow"			// イベント受信専用の非表示ウィンドウ
#define CONFIG_DLG_CLASS_NAME L"PaletteHistoryConfigDialog"	// 「設定」メニューから開く設定ダイアログ
#define IDC_EDIT_PALETTE_NAME 2001
#define IDC_RADIO_FOCUS       2002
#define IDC_RADIO_DEBOUNCE    2003
#define IDC_EDIT_DEBOUNCE_SEC 2004
#define IDC_CHECK_PROTECT     2005
#define IDC_BTN_OK            2006
#define IDC_BTN_CANCEL        2007
#define IDC_RADIO_KEYONLY     2008
#define IDC_CHECK_PALETTE_OPEN 2009
#define IDC_CHECK_LOG_UPDATE  2010

#define WM_APP_FOCUS_CHANGED  (WM_APP + 1)
#define WM_APP_OBJECT_UPDATED (WM_APP + 2)
#define TIMER_ID_WAIT_EDIT_SETTLE 1	// 本体側の編集操作が完了するまでイベント処理を先送りするためのポーリング用タイマー
#define EDIT_SETTLE_POLL_MS 10			// 編集操作完了の再チェック間隔(g_debounce_secondsとは別物)
#define EDIT_SETTLE_MS 150				// ボタン解放・最後のイベントの両方からこの時間が経過したら本体の編集が確定したとみなす

//---------------------------------------------------------------------
//	グローバルハンドル
//---------------------------------------------------------------------
EDIT_HANDLE* edit_handle = nullptr;
LOG_HANDLE* logger = nullptr;
CONFIG_HANDLE* config = nullptr;
HWND g_hwnd = nullptr;				// イベント処理用の非表示ウィンドウ (UIは持たない)

// 以下は設定ダイアログを開いている間のみ有効な、ダイアログ内コントロールのハンドル
HWND g_edit_palette_name = nullptr;
HWND g_radio_focus = nullptr;
HWND g_radio_debounce = nullptr;
HWND g_radio_keyonly = nullptr;
HWND g_edit_debounce_sec = nullptr;
HWND g_check_protect = nullptr;
HWND g_check_palette_open = nullptr;
HWND g_check_log_update = nullptr;
HWND g_static_note = nullptr;	// ショートカットキーの案内(補注)。小さいフォントで表示する
HFONT g_note_font = nullptr;	// 補注用のフォント

//---------------------------------------------------------------------
//	設定
//---------------------------------------------------------------------
// FocusConfirm : 選択オブジェクト変更時に更新 (フォーカスが外れた時、値の変化分をpush)
// Debounce     : 即時更新 (最終更新からg_debounce_seconds秒経つ前に再度更新された場合は前の更新と統合する)
// KeyOnly      : 上記の自動pushを行わず、手動pushコマンド(キー割り当て)でのみpushする
// ※手動pushコマンドはモードに関わらず常に有効(いつでも任意のタイミングでpush可能)
enum class UpdateMode { FocusConfirm, Debounce, KeyOnly };
std::wstring g_target_palette = L"history";
UpdateMode g_update_mode = UpdateMode::Debounce; // 既定は即時更新モード
int g_debounce_seconds = 2; // 前の色と今の色をまとめる(左上のスロットを更新する)かどうかの閾値
bool g_protect_labeled = true; // trueの場合、ラベル付きスロットは履歴更新の対象外にする
bool g_only_when_palette_open = false; // trueの場合、色設定ウィンドウで対象パレットを開いている時だけpushする
bool g_log_on_update = false; // trueの場合、履歴更新時に「履歴を更新しました」のログを出す

//---------------------------------------------------------------------
//	実行時状態
//---------------------------------------------------------------------

class ColorItemKey {
  public:
    EFFECT_HANDLE effect;
    std::wstring item_name;
    ColorItemKey(EFFECT_HANDLE effect, const std::wstring& item_name) : effect(effect), item_name(item_name) {}

    bool operator==(const ColorItemKey& other) const {
        return effect == other.effect && item_name == other.item_name;
    }
};

// オブジェクトが持つ1つの色設定項目の値
struct ColorItemValue {
	ColorItemKey key;
	unsigned char r = 0, g = 0, b = 0;
};

OBJECT_HANDLE g_last_focus_object = nullptr;
bool g_has_last_focus = false;
std::vector<ColorItemValue> g_focus_snapshot; // g_last_focus_objectがフォーカスされた時点の色情報

struct HistoryWorkingSet {
	bool valid = false;
	std::vector<unsigned char> r, g, b;	// サイズ64、現在の内容
	std::vector<int> free_order;			// 保護されていないスロット番号、先頭=最新
	std::map<int, std::wstring> label_map;	// 保護スロットのラベル (index -> ラベル文字列)
};

class LastUpdateInfo {
  public:
    std::chrono::steady_clock::time_point last_update_time;
    HistoryWorkingSet original_working_set;
    std::vector<ColorItemKey> changed_keys; // 前回pushで実際に変化した項目キー(統合可否の判定に使う)
};

std::optional<LastUpdateInfo> g_last_update_info;

// 本体側の編集操作(ドラッグ等)の完了を待ってから処理するイベントの保留状態と、判定用の時刻(GetTickCount64の値)
bool g_pending_focus_change = false;
bool g_pending_object_update = false;
ULONGLONG g_last_event_tick = 0;
ULONGLONG g_button_release_tick = 0;

//---------------------------------------------------------------------
//	汎用プラグイン構造体定義
//---------------------------------------------------------------------
COMMON_PLUGIN_TABLE common_plugin_table = {
	L"Palette History",
	L"Palette History version 1.3 By teruyoshi",
};

EXTERN_C __declspec(dllexport) void InitializeLogger(LOG_HANDLE* handle) {
	logger = handle;
}
EXTERN_C __declspec(dllexport) void InitializeConfig(CONFIG_HANDLE* handle) {
	config = handle;
}
EXTERN_C __declspec(dllexport) COMMON_PLUGIN_TABLE* GetCommonPluginTable(void) {
	return &common_plugin_table;
}

void log_line(const std::wstring& message) {
	if (logger) logger->log(logger, message.c_str());
}

//=======================================================================
//	UTF-8 <-> UTF-16 変換ヘルパー
//=======================================================================
std::wstring utf8_to_wide(const std::string& s) {
	if (s.empty()) return L"";
	int wlen = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
	std::wstring w(wlen, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), wlen);
	return w;
}
std::string wide_to_utf8(const std::wstring& s) {
	if (s.empty()) return "";
	int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
	std::string b(len, '\0');
	WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), b.data(), len, nullptr, nullptr);
	return b;
}
bool read_file_utf8(const std::wstring& path, std::wstring& out_text) {
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	DWORD size = GetFileSize(file, nullptr);
	std::string buf(size, '\0');
	DWORD read = 0;
	ReadFile(file, buf.data(), size, &read, nullptr);
	CloseHandle(file);
	buf.resize(read);
	out_text = utf8_to_wide(buf);
	return true;
}
bool write_file_utf8(const std::wstring& path, const std::wstring& text) {
	std::string buf = wide_to_utf8(text);
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	DWORD written = 0;
	WriteFile(file, buf.data(), (DWORD)buf.size(), &written, nullptr);
	CloseHandle(file);
	return true;
}

//=======================================================================
//	設定ファイル (アプリケーションデータフォルダ\Plugin\PaletteHistorySettings.ini, 独自key=value形式)
//=======================================================================
std::wstring get_settings_path() {
	return std::wstring(config->app_data_path) + L"\\Plugin\\PaletteHistorySettings.ini";
}
void load_settings() {
	std::wstring text;
	if (!read_file_utf8(get_settings_path(), text)) return;
	std::wistringstream iss(text);
	std::wstring line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == L'\r') line.pop_back();
		size_t eq = line.find(L'=');
		if (eq == std::wstring::npos) continue;
		std::wstring key = line.substr(0, eq), value = line.substr(eq + 1);
		if (key == L"palette" && !value.empty()) g_target_palette = value;
		else if (key == L"mode") {
			if (value == L"debounce") g_update_mode = UpdateMode::Debounce;
			else if (value == L"keyonly") g_update_mode = UpdateMode::KeyOnly;
			else g_update_mode = UpdateMode::FocusConfirm;
		}
		else if (key == L"debounce_sec") g_debounce_seconds = std::max(1, _wtoi(value.c_str()));
		else if (key == L"protect") g_protect_labeled = (value == L"1");
		else if (key == L"require_palette_open") g_only_when_palette_open = (value == L"1");
		else if (key == L"log_update") g_log_on_update = (value == L"1");
	}
}
void save_settings() {
	std::wstringstream ss;
	ss << L"palette=" << g_target_palette << L"\n";
	ss << L"mode=" << (g_update_mode == UpdateMode::Debounce ? L"debounce" : g_update_mode == UpdateMode::KeyOnly ? L"keyonly" : L"focus") << L"\n";
	ss << L"debounce_sec=" << g_debounce_seconds << L"\n";
	ss << L"protect=" << (g_protect_labeled ? L"1" : L"0") << L"\n";
	ss << L"require_palette_open=" << (g_only_when_palette_open ? L"1" : L"0") << L"\n";
	ss << L"log_update=" << (g_log_on_update ? L"1" : L"0") << L"\n";
	write_file_utf8(get_settings_path(), ss.str());
}

//=======================================================================
//	.paletteファイルの直接読み書き
//	フォーマット: 各行 "index=RRGGBB" または "index=RRGGBB|ラベル名"
//	(SDKのPALETTE_INFOにはラベル情報が無いため、色とラベルの基準値はファイルを直読みして得る)
//=======================================================================
struct PaletteSlotText {
	bool exists = false;			// この行が.paletteファイルに存在するか
	unsigned char r = 0, g = 0, b = 0;
	std::wstring label;			// ラベルが無い場合は空文字
	bool has_label = false;
};

std::wstring get_palette_file_path(const std::wstring& name) {
	return std::wstring(config->app_data_path) + L"\\Default\\" + name + L".palette";
}

bool parse_hex_byte(const std::wstring& s, size_t pos, unsigned char& out) {
	if (pos + 2 > s.size()) return false;
	wchar_t buf[3] = { s[pos], s[pos + 1], 0 };
	wchar_t* end = nullptr;
	long v = wcstol(buf, &end, 16);
	if (end != buf + 2) return false;
	out = (unsigned char)v;
	return true;
}

// .paletteファイルを読み、全64スロット分の情報を得る
bool read_palette_file(const std::wstring& name, std::vector<PaletteSlotText>& slots, std::wstring& raw_dump) {
	slots.assign(PALETTE_INFO::PALETTE_NUM, PaletteSlotText{});
	std::wstring text;
	if (!read_file_utf8(get_palette_file_path(name), text)) return false;
	raw_dump = text;

	std::wistringstream iss(text);
	std::wstring line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == L'\r') line.pop_back();
		if (line.empty()) continue;
		size_t eq = line.find(L'=');
		if (eq == std::wstring::npos) continue;
		int idx = _wtoi(line.substr(0, eq).c_str());
		if (idx < 0 || idx >= PALETTE_INFO::PALETTE_NUM) continue;

		size_t color_start = eq + 1;
		size_t bar = line.find(L'|', color_start);
		std::wstring color_text = (bar == std::wstring::npos) ? line.substr(color_start) : line.substr(color_start, bar - color_start);

		PaletteSlotText slot;
		slot.exists = true;
		unsigned char r = 0, g = 0, b = 0;
		if (color_text.size() >= 6 && parse_hex_byte(color_text, 0, r) && parse_hex_byte(color_text, 2, g) && parse_hex_byte(color_text, 4, b)) {
			slot.r = r; slot.g = g; slot.b = b;
		}
		if (bar != std::wstring::npos) {
			slot.has_label = true;
			slot.label = line.substr(bar + 1);
		}
		slots[idx] = slot;
	}
	return true;
}

// 指定インデックスのラベルを直接ファイルへ書き戻す (set_palette_info実行後の
// ラベル消失を検知した場合の応急パッチ用。既存の色情報行はそのまま維持する)
void patch_missing_labels(const std::wstring& name, const std::map<int, std::wstring>& expected_labels) {
	std::wstring text;
	if (!read_file_utf8(get_palette_file_path(name), text)) return;

	std::wistringstream iss(text);
	std::vector<std::wstring> lines;
	std::wstring line;
	bool changed = false;
	while (std::getline(iss, line)) {
		bool had_cr = (!line.empty() && line.back() == L'\r');
		if (had_cr) line.pop_back();
		if (!line.empty()) {
			size_t eq = line.find(L'=');
			if (eq != std::wstring::npos) {
				int idx = _wtoi(line.substr(0, eq).c_str());
				auto it = expected_labels.find(idx);
				if (it != expected_labels.end() && line.find(L'|') == std::wstring::npos) {
					line += L"|" + it->second;
					changed = true;
				}
			}
		}
		lines.push_back(line + (had_cr ? L"\r" : L""));
	}
	if (!changed) return;

	std::wstringstream out;
	for (auto& l : lines) out << l << L"\n";
	write_file_utf8(get_palette_file_path(name), out.str());
	log_line(L"[PaletteHistory] set_palette_info後に消えたラベルを検知し復元しました");
}

//=======================================================================
//	パレット未作成時のブートストラップ
//	set_palette_info()は既存パレットの更新専用で新規作成はできないため、
//	.paletteファイルを直接生成し、再起動してもらう
//=======================================================================
void bootstrap_palette_if_missing() {
	std::wstring dump;
	std::vector<PaletteSlotText> slots;
	if (read_palette_file(g_target_palette, slots, dump)) return; // 既に存在する

	std::wstringstream ss;
	for (int i = 0; i < PALETTE_INFO::PALETTE_NUM; i++) { // 初期値は全て白(ffffff)で作る
		ss << i << L"=ffffff\n";
	}
	if (write_file_utf8(get_palette_file_path(g_target_palette), ss.str())) {
		MessageBoxW(g_hwnd,
			(L"パレット「" + g_target_palette + L"」が存在しなかったため新規作成しました。\n"
			L"AviUtl2を再起動すると認識されます。再起動するまで履歴の記録は行われません。").c_str(),
			L"Palette History", MB_OK | MB_ICONINFORMATION);
	}
}

//=======================================================================
//	MRU方式でのパレット更新
//	保護スロット(ラベル付き)は動かさず、それ以外のスロットで
//	新しい色を先頭に、既存重複は同一色スロットを先頭に繰り上げる。
//=======================================================================

// パレットの現在値とラベルは.paletteファイルの直読みから取得する。
// (get_palette_infoのみに頼らない理由: セッション中の古いスナップショットを
//  返すことがあるため。詳細は本ファイル冒頭のコメントを参照)
bool load_working_set(HistoryWorkingSet& ws) {
	std::wstring dump;
	std::vector<PaletteSlotText> slots;
	if (!read_palette_file(g_target_palette, slots, dump)) return false;

	ws.r.assign(PALETTE_INFO::PALETTE_NUM, 0);
	ws.g.assign(PALETTE_INFO::PALETTE_NUM, 0);
	ws.b.assign(PALETTE_INFO::PALETTE_NUM, 0);
	ws.free_order.clear();
	ws.label_map.clear();
	for (int i = 0; i < PALETTE_INFO::PALETTE_NUM; i++) {
		ws.r[i] = slots[i].r; ws.g[i] = slots[i].g; ws.b[i] = slots[i].b;
		if (g_protect_labeled && slots[i].has_label) {
			ws.label_map[i] = slots[i].label;
		} else {
			ws.free_order.push_back(i);
		}
	}
	ws.valid = true;
	return true;
}

// メモリ上のworking setにMRU更新を適用する
void apply_mru_update(HistoryWorkingSet& ws, unsigned char r, unsigned char g, unsigned char b) {
	if (ws.free_order.empty()) return;

	// 昇順のスロット番号順に現在の値を取り出す
	std::vector<unsigned char> vr, vg, vb;
	for (int idx : ws.free_order) { vr.push_back(ws.r[idx]); vg.push_back(ws.g[idx]); vb.push_back(ws.b[idx]); }

	int match_pos = -1;
	for (size_t p = 0; p < vr.size(); p++) {
		if (vr[p] == r && vg[p] == g && vb[p] == b) {
			match_pos = (int)p;
			break;
		}
	}

	if (match_pos >= 0) {
		// 既存の同色があれば先頭へ繰り上げる
		unsigned char mr = vr[match_pos], mg = vg[match_pos], mb = vb[match_pos];
		vr.erase(vr.begin() + match_pos); vg.erase(vg.begin() + match_pos); vb.erase(vb.begin() + match_pos);
		vr.insert(vr.begin(), mr); vg.insert(vg.begin(), mg); vb.insert(vb.begin(), mb);
	} else {
		// 新しい色を先頭に挿入し、末尾を1つ押し出す
		vr.insert(vr.begin(), r); vg.insert(vg.begin(), g); vb.insert(vb.begin(), b);
		vr.pop_back(); vg.pop_back(); vb.pop_back();
	}

	// スロット番号(free_order、昇順固定)へ値を書き戻す
	for (size_t p = 0; p < ws.free_order.size(); p++) {
		int idx = ws.free_order[p];
		ws.r[idx] = vr[p]; ws.g[idx] = vg[p]; ws.b[idx] = vb[p];
	}
}

// working setの内容をset_palette_info経由で書き込み、ラベル消失があれば復元する
void flush_working_set(EDIT_SECTION* edit, const HistoryWorkingSet& ws) {
	PALETTE_INFO info = {};
	for (int i = 0; i < PALETTE_INFO::PALETTE_NUM; i++) {
		info.color[i].r = ws.r[i]; info.color[i].g = ws.g[i]; info.color[i].b = ws.b[i]; info.color[i].a = 255;
	}
	edit->set_palette_info(g_target_palette.c_str(), &info, sizeof(PALETTE_INFO));

	// set_palette_info()実行後にラベルが消えていないか確認し、消えていれば復元する
	if (!ws.label_map.empty()) {
		patch_missing_labels(g_target_palette, ws.label_map);
	}
	if (g_log_on_update) log_line(L"[PaletteHistory] 履歴を更新しました");
}

//=======================================================================
//	オブジェクトの色設定項目を全て走査する。
//	get_effect_list()でエフェクトハンドルを列挙し、enum_effect_item()で
//	COLOR型の項目名を調べ、get_effect_item_value()で実際の値を読む。
//	(ここでは値の収集のみ行い、履歴への反映は行わない)
//=======================================================================
bool parse_color_value(const std::string& value_utf8, unsigned char& r, unsigned char& g, unsigned char& b) {
	// 想定フォーマット: 6桁16進("RRGGBB")。透明色等でこの形式でない場合はfalse
	std::wstring w = utf8_to_wide(value_utf8);
	if (w.size() < 6) return false;
	std::wstring hex = w.substr(w.size() - 6);
	unsigned char rr, gg, bb;
	if (!parse_hex_byte(hex, 0, rr) || !parse_hex_byte(hex, 2, gg) || !parse_hex_byte(hex, 4, bb)) return false;
	r = rr; g = gg; b = bb;
	return true;
}

void collect_object_colors(EDIT_SECTION* edit, OBJECT_HANDLE object, std::vector<ColorItemValue>& out) {
	out.clear();
	if (!object) return;

	int effect_num = edit->get_effect_list(object, nullptr, 0);
	if (effect_num <= 0) return;
	std::vector<EFFECT_HANDLE> effects(effect_num);
	effect_num = edit->get_effect_list(object, effects.data(), effect_num);

	for (int i = 0; i < effect_num; i++) {
		EFFECT_HANDLE fx = effects[i];
		LPCWSTR name = edit->get_effect_name(fx);
		if (!name) continue;
		std::wstring base(name);
		std::vector<std::wstring> color_items;
		edit_handle->enum_effect_item(base.c_str(), &color_items, [](void* param, LPCWSTR item_name, int type) {
			if (type != EDIT_HANDLE::EFFECT_ITEM_TYPE_COLOR) return;
			static_cast<std::vector<std::wstring>*>(param)->push_back(item_name);
		});

		for (auto& item_name : color_items) {
			LPCSTR value = edit->get_effect_item_value(fx, item_name.c_str());
			if (!value) continue;
			unsigned char r, g, b;
			if (parse_color_value(value, r, g, b)) {
				out.push_back(ColorItemValue{ ColorItemKey(fx, item_name), r, g, b });
			}
		}
	}
}

// 色設定ウィンドウで現在開かれているパレット名が対象パレット(g_target_palette)と
// 一致するか調べる。get_palette_name()はラベル付きの場合「ラベル名.パレット名」形式に
// なることがあるとSDKのコメントにあるため、末尾一致(拡張子的な扱い)も許容する。
bool is_target_palette_open(EDIT_SECTION* edit) {
	LPCWSTR current = edit->get_palette_name();
	if (!current) return false;
	std::wstring name(current);
	if (name == g_target_palette) return true;
	std::wstring suffix = L"." + g_target_palette;
	return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 2つのColorItemKey集合が同じかどうかを判定する。
// Debounce時に別の項目(別のColorItemKey)への変更を前回のpushと統合しないための統合可否判定に使う
bool same_key_set(const std::vector<ColorItemKey>& a, const std::vector<ColorItemKey>& b) {
	if (a.size() != b.size()) return false;
	for (auto& ka : a) {
		bool found = false;
		for (auto& kb : b) {
			if (ka == kb) { found = true; break; }
		}
		if (!found) return false;
	}
	return true;
}

// beforeとafterを項目キーで突き合わせ、値が変化した(または新規に増えた)色だけを履歴へ反映する。
// respect_palette_open_option: trueの場合のみ「historyパレットを開いているときのみ更新する」
// オプションを適用する。手動pushコマンドはこのオプションに関わらず常に実行したいためfalseを渡す。
// use_previous_snapshot_if_not_stale: 一定秒数以内に前回のpushがあれば、かつ変化した項目が前回と
// 同じであれば、前回のpush時点のスナップショットをbeforeとして使う。
void push_changed_colors(EDIT_SECTION* edit, const std::vector<ColorItemValue>& before, const std::vector<ColorItemValue>& after, bool respect_palette_open_option, bool use_previous_snapshot_if_not_stale) {
	if (respect_palette_open_option && g_only_when_palette_open && !is_target_palette_open(edit)) return;

	std::vector<std::array<unsigned char, 3>> changed;
	std::vector<ColorItemKey> changed_keys;
	for (auto& cur : after) {
		bool same_as_before = false;
		for (auto& prev : before) {
			if (prev.key == cur.key) {
				same_as_before = (prev.r == cur.r && prev.g == cur.g && prev.b == cur.b);
				break;
			}
		}
		if (!same_as_before) {
			changed.push_back({ cur.r, cur.g, cur.b });
			changed_keys.push_back(cur.key);
		}
	}
	if (changed.empty()) return;

	// 変化した色をメモリ上でまとめて反映
	HistoryWorkingSet ws;
	if (!load_working_set(ws)) {
		log_line(L"[PaletteHistory] パレット「" + g_target_palette + L"」が見つからないため更新をスキップしました");
		return;
	}
	if (use_previous_snapshot_if_not_stale && g_last_update_info.has_value()) {
		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_last_update_info->last_update_time).count();
		if (elapsed <= g_debounce_seconds && same_key_set(g_last_update_info->changed_keys, changed_keys)) {
			ws = g_last_update_info->original_working_set; // 前回push時点のスナップショットを使う
		}
	}
	HistoryWorkingSet original_ws = ws; // 元の状態を保持
	for (auto& c : changed) {
		apply_mru_update(ws, c[0], c[1], c[2]);
	}
	flush_working_set(edit, ws);

	g_last_update_info = LastUpdateInfo{ std::chrono::steady_clock::now(), original_ws, changed_keys };
}

//=======================================================================
//	イベントコールバック
//=======================================================================
void on_focus_object_changed(void* param) {
	PostMessage(g_hwnd, WM_APP_FOCUS_CHANGED, 0, 0);
}
void on_object_updated(void* param) {
	PostMessage(g_hwnd, WM_APP_OBJECT_UPDATED, 0, 0);
}

//=======================================================================
//	手動pushコマンド
//=======================================================================
void on_manual_push_command(EDIT_SECTION* edit) {
	OBJECT_HANDLE obj = edit->get_focus_object();
	std::vector<ColorItemValue> current;
	collect_object_colors(edit, obj, current);
	push_changed_colors(edit, g_focus_snapshot, current, false, false); // 手動pushは常に実行する
	g_focus_snapshot = current; // 次回比較の基準を更新
}

//=======================================================================
//	ウィンドウプロシージャ
//=======================================================================
void apply_settings_from_ui() {
	wchar_t buf[256];
	GetWindowTextW(g_edit_palette_name, buf, 256);
	std::wstring name = buf;
	if (!name.empty()) g_target_palette = name;
	if (SendMessage(g_radio_debounce, BM_GETCHECK, 0, 0) == BST_CHECKED) g_update_mode = UpdateMode::Debounce;
	else if (SendMessage(g_radio_keyonly, BM_GETCHECK, 0, 0) == BST_CHECKED) g_update_mode = UpdateMode::KeyOnly;
	else g_update_mode = UpdateMode::FocusConfirm;
	GetWindowTextW(g_edit_debounce_sec, buf, 256);
	g_debounce_seconds = std::max(1, _wtoi(buf));
	g_protect_labeled = (SendMessage(g_check_protect, BM_GETCHECK, 0, 0) == BST_CHECKED);
	g_only_when_palette_open = (SendMessage(g_check_palette_open, BM_GETCHECK, 0, 0) == BST_CHECKED);
	g_log_on_update = (SendMessage(g_check_log_update, BM_GETCHECK, 0, 0) == BST_CHECKED);
}

// 本体側でマウスによる編集操作(ドラッグ等)が継続中かどうかを調べる。
bool is_host_edit_operation_active() {
	if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) return true;
	HWND fg = GetForegroundWindow();
	if (!fg) return false;
	GUITHREADINFO gti = { sizeof(GUITHREADINFO) };
	if (!GetGUIThreadInfo(GetWindowThreadProcessId(fg, nullptr), &gti)) return false;
	if (gti.hwndCapture) return true;
	return (gti.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0;
}

// Debounceモードの実更新処理。本体側の編集操作が完了している(ドラッグ中でない)ことを
// 呼び出し側で確認してから呼ぶ。
void run_debounce_push() {
	edit_handle->call_edit_section_param(nullptr, [](void*, EDIT_SECTION* edit) {
		OBJECT_HANDLE obj = edit->get_focus_object();
		std::vector<ColorItemValue> current;
		collect_object_colors(edit, obj, current);
		push_changed_colors(edit, g_focus_snapshot, current, true, true);
		g_focus_snapshot = current; // 次回のデバウンス比較の基準を更新
	});
}

// 選択オブジェクト変更時の処理。本体側の編集操作が完了していることを呼び出し側で確認してから呼ぶ。
void run_focus_change() {
	edit_handle->call_edit_section_param(nullptr, [](void*, EDIT_SECTION* edit) {
		OBJECT_HANDLE new_focus = edit->get_focus_object();
		if (!g_has_last_focus || g_last_focus_object != new_focus) {
			// フォーカスが外れる直前のオブジェクトについて、フォーカスされた
			// 時点で取ったスナップショット(g_focus_snapshot)と現在値を比較し、
			// 実際に値が変わった項目だけを履歴へpushする
			if (g_update_mode == UpdateMode::FocusConfirm && g_has_last_focus && g_last_focus_object) {
				std::vector<ColorItemValue> current;
				collect_object_colors(edit, g_last_focus_object, current);
				push_changed_colors(edit, g_focus_snapshot, current, true, false);
			}
			// 新しくフォーカスされたオブジェクトの色情報を次回比較用の基準値として保存
			collect_object_colors(edit, new_focus, g_focus_snapshot);
			g_last_focus_object = new_focus;
			g_has_last_focus = true;
		}
	});
}

// 本体側の編集操作の完了待ちを開始する(判定はWM_TIMER側)
void start_wait_edit_settle(HWND hwnd) {
	g_last_event_tick = GetTickCount64();
	SetTimer(hwnd, TIMER_ID_WAIT_EDIT_SETTLE, EDIT_SETTLE_POLL_MS, nullptr);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	switch (message) {
		case WM_APP_FOCUS_CHANGED:
			g_pending_focus_change = true;
			start_wait_edit_settle(hwnd);
			return 0;

		case WM_APP_OBJECT_UPDATED: // 即時更新モードで使用
			if (g_update_mode == UpdateMode::Debounce) {
				g_pending_object_update = true;
				start_wait_edit_settle(hwnd);
			}
			return 0;

		case WM_TIMER:
			if (wparam == TIMER_ID_WAIT_EDIT_SETTLE) {
				if (is_host_edit_operation_active()) {
					g_button_release_tick = 0;
					return 0;
				}
				ULONGLONG now = GetTickCount64();
				if (g_button_release_tick == 0) g_button_release_tick = now;
				if (now - std::max(g_button_release_tick, g_last_event_tick) < EDIT_SETTLE_MS) return 0;
				KillTimer(hwnd, TIMER_ID_WAIT_EDIT_SETTLE);
				g_button_release_tick = 0;
				if (g_pending_focus_change) {
					g_pending_focus_change = false;
					run_focus_change();
				}
				if (g_pending_object_update) {
					g_pending_object_update = false;
					if (g_update_mode == UpdateMode::Debounce) run_debounce_push();
				}
				return 0;
			}
			break;
	}
	return DefWindowProc(hwnd, message, wparam, lparam);
}

//=======================================================================
//	設定ダイアログ (「設定」→「Palette History設定」から開く)
//=======================================================================
void populate_dialog_from_settings() {
	SetWindowTextW(g_edit_palette_name, g_target_palette.c_str());
	HWND checked = g_radio_focus;
	if (g_update_mode == UpdateMode::Debounce) checked = g_radio_debounce;
	else if (g_update_mode == UpdateMode::KeyOnly) checked = g_radio_keyonly;
	SendMessage(checked, BM_SETCHECK, BST_CHECKED, 0);
	wchar_t buf[16];
	swprintf_s(buf, L"%d", g_debounce_seconds);
	SetWindowTextW(g_edit_debounce_sec, buf);
	SendMessage(g_check_protect, BM_SETCHECK, g_protect_labeled ? BST_CHECKED : BST_UNCHECKED, 0);
	SendMessage(g_check_palette_open, BM_SETCHECK, g_only_when_palette_open ? BST_CHECKED : BST_UNCHECKED, 0);
	SendMessage(g_check_log_update, BM_SETCHECK, g_log_on_update ? BST_CHECKED : BST_UNCHECKED, 0);
}

LRESULT CALLBACK config_dlg_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
	switch (message) {
		case WM_COMMAND:
			switch (LOWORD(wparam)) {
				case IDC_BTN_OK:
					apply_settings_from_ui();
					save_settings();
					log_line(L"[PaletteHistory] 設定を保存しました");
					DestroyWindow(hwnd);
					return 0;
				case IDC_BTN_CANCEL:
					DestroyWindow(hwnd);
					return 0;
			}
			break;

		case WM_CLOSE:
			DestroyWindow(hwnd);
			return 0;

		case WM_CTLCOLORSTATIC:
			if ((HWND)lparam == g_static_note) {
				HDC hdc = (HDC)wparam;
				SetTextColor(hdc, RGB(110, 110, 110));
				SetBkMode(hdc, TRANSPARENT);
				return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
			}
			break;

		case WM_DESTROY:
			g_edit_palette_name = g_radio_focus = g_radio_debounce = g_radio_keyonly = g_edit_debounce_sec = g_check_protect = g_check_palette_open = g_check_log_update = g_static_note = nullptr;
			PostQuitMessage(0); // このウィンドウ専用のメッセージループのみを抜ける
			return 0;
	}
	return DefWindowProc(hwnd, message, wparam, lparam);
}
// 設定ダイアログのUI
void show_config_dialog(HWND parent, HINSTANCE dll_hinst) {
	int dw = 430, dh = 520;
	int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
	if (parent && IsWindow(parent)) {
		RECT prc;
		GetWindowRect(parent, &prc);
		x = prc.left + ((prc.right - prc.left) - dw) / 2;
		y = prc.top + ((prc.bottom - prc.top) - dh) / 2;
	}

	(void)dll_hinst;
	HINSTANCE hinst = GetModuleHandle(0);
	HWND dlg = CreateWindowEx(WS_EX_DLGMODALFRAME,
		CONFIG_DLG_CLASS_NAME, config->translate(config, L"Palette History設定"),
		WS_POPUP | WS_CAPTION | WS_SYSMENU,
		x, y, dw, dh, parent, nullptr, hinst, nullptr);
	if (!dlg) return;

	CreateWindowEx(0, WC_STATIC, config->translate(config, L"対象パレット名："), WS_VISIBLE | WS_CHILD, 16, 16, 170, 30, dlg, nullptr, hinst, nullptr);
	g_edit_palette_name = CreateWindowEx(WS_EX_CLIENTEDGE, WC_EDIT, L"history", WS_VISIBLE | WS_CHILD | WS_TABSTOP,
		180, 18, 170, 26, dlg, (HMENU)IDC_EDIT_PALETTE_NAME, hinst, nullptr);

	g_radio_focus = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"選択オブジェクト変更時に更新"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP,
		16, 64, 320, 24, dlg, (HMENU)IDC_RADIO_FOCUS, hinst, nullptr);
	g_radio_debounce = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"即時更新"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTORADIOBUTTON,
		16, 100, 320, 24, dlg, (HMENU)IDC_RADIO_DEBOUNCE, hinst, nullptr);

	CreateWindowEx(0, WC_STATIC, config->translate(config, L"纏め秒数閾値："), WS_VISIBLE | WS_CHILD, 34, 130, 170, 30, dlg, nullptr, hinst, nullptr);
	g_edit_debounce_sec = CreateWindowEx(WS_EX_CLIENTEDGE, WC_EDIT, L"2", WS_VISIBLE | WS_CHILD | WS_TABSTOP | ES_NUMBER,
		180, 132, 60, 26, dlg, (HMENU)IDC_EDIT_DEBOUNCE_SEC, hinst, nullptr);
	CreateWindowEx(0, WC_STATIC, config->translate(config, L"秒"), WS_VISIBLE | WS_CHILD, 250, 130, 30, 30, dlg, nullptr, hinst, nullptr);

	g_radio_keyonly = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"キーを押した時のみ更新"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTORADIOBUTTON,
		16, 168, 300, 24, dlg, (HMENU)IDC_RADIO_KEYONLY, hinst, nullptr);

	// 補注は小さく表示
	if (!g_note_font) {
		NONCLIENTMETRICSW ncm = { sizeof(ncm) };
		SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
		LOGFONTW lf = ncm.lfMessageFont;
		g_note_font = CreateFontIndirectW(&lf);
	}
	g_static_note = CreateWindowEx(0, WC_STATIC,
		config->translate(config, L"※手動更新のショートカットキーは左上メニューの\n「設定」→「ショートカットキーの設定」で\n「Palette History: カラーヒストリーパレットに\n現在の色を挿入」に割り当ててください。"),
		WS_VISIBLE | WS_CHILD, 34, 194, 340, 90, dlg, nullptr, hinst, nullptr);
	if (g_note_font) SendMessage(g_static_note, WM_SETFONT, (WPARAM)g_note_font, TRUE);

	g_check_protect = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"名前付きスロットを保護"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
		16, 300, 300, 24, dlg, (HMENU)IDC_CHECK_PROTECT, hinst, nullptr);

	g_check_palette_open = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"対象パレットを開いているときのみ更新"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
		16, 328, 400, 24, dlg, (HMENU)IDC_CHECK_PALETTE_OPEN, hinst, nullptr);

	g_check_log_update = CreateWindowEx(0, WC_BUTTON, config->translate(config, L"履歴更新時にログを出力する"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
		16, 356, 340, 24, dlg, (HMENU)IDC_CHECK_LOG_UPDATE, hinst, nullptr);

	CreateWindowEx(0, WC_BUTTON, config->translate(config, L"OK"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_DEFPUSHBUTTON | WS_GROUP,
		75, 414, 100, 30, dlg, (HMENU)IDC_BTN_OK, hinst, nullptr);
	CreateWindowEx(0, WC_BUTTON, config->translate(config, L"キャンセル"), WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
		235, 414, 100, 30, dlg, (HMENU)IDC_BTN_CANCEL, hinst, nullptr);

	SendMessage(dlg, DM_SETDEFID, IDC_BTN_OK, 0);
	populate_dialog_from_settings();

	EnableWindow(parent, FALSE);
	ShowWindow(dlg, SW_SHOW);
	UpdateWindow(dlg);

	MSG msg;
	while (GetMessage(&msg, nullptr, 0, 0)) {
		if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && msg.hwnd != nullptr && GetAncestor(msg.hwnd, GA_ROOT) == dlg) {
			DestroyWindow(dlg);
			continue;
		}
		if (!IsDialogMessage(dlg, &msg)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	EnableWindow(parent, TRUE);
	SetForegroundWindow(parent);
}

void on_config_menu(HWND hwnd, HINSTANCE dll_hinst) {
	show_config_dialog(hwnd, dll_hinst);
}

//=======================================================================
//	プラグイン登録関数
//=======================================================================
EXTERN_C __declspec(dllexport) void RegisterPlugin(HOST_APP_TABLE* host) {
	// イベント処理専用の非表示ウィンドウ
	WNDCLASSEXW wcex = {};
	wcex.cbSize = sizeof(WNDCLASSEX);
	wcex.lpszClassName = WINDOW_CLASS_NAME;
	wcex.lpfnWndProc = wnd_proc;
	wcex.hInstance = GetModuleHandle(0);
	wcex.hCursor = LoadCursor(NULL, IDC_ARROW);
	if (!RegisterClassEx(&wcex)) return;

	g_hwnd = CreateWindowEx(0, WINDOW_CLASS_NAME, WINDOW_CLASS_NAME, WS_POPUP,
		0, 0, 0, 0, nullptr, nullptr, GetModuleHandle(0), nullptr);
	if (!g_hwnd) return;

	// 設定ダイアログ用ウィンドウクラス
	WNDCLASSEXW cfg_wcex = {};
	cfg_wcex.cbSize = sizeof(WNDCLASSEX);
	cfg_wcex.lpszClassName = CONFIG_DLG_CLASS_NAME;
	cfg_wcex.lpfnWndProc = config_dlg_proc;
	cfg_wcex.hInstance = GetModuleHandle(0);
	cfg_wcex.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
	cfg_wcex.hCursor = LoadCursor(NULL, IDC_ARROW);
	if (!RegisterClassEx(&cfg_wcex)) return;

	edit_handle = host->create_edit_handle();

	load_settings();
	bootstrap_palette_if_missing();

	// AviUtl2本体の「設定」メニューに「Palette History設定」を追加
	host->register_config_menu(L"Palette History設定", on_config_menu);
	// AviUtl2本体の「ショートカットキーの設定」に手動pushコマンド呼び出しキーを追加
	host->register_edit_menu(L"Palette History: カラーヒストリーパレットに現在の色を挿入", on_manual_push_command);
	host->register_event_listener(EVENT_TYPE::CHANGE_FOCUS_OBJECT, nullptr, on_focus_object_changed);
	host->register_event_listener(EVENT_TYPE::UPDATE_OBJECT, nullptr, on_object_updated);
}
