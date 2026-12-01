# zmk-feature-runtime-holdtap

ZMK のホールドタップ（`&lt` / `&mt` / 自作ホールドタップ）の設定を、**ファームウェアを書き直さずに実行時に変更**できるようにするモジュールです。
変更した値は再起動後も保持され、[DYA Studio](https://github.com/cormoran/dya-studio) の「Advanced Settings（詳細設定）」から編集できます。

*English below.*

## 仕組み

- ZMK 標準の `app/src/behaviors/behavior_hold_tap.c`（cormoran/zmk `e5c9b69`）をベースにした新しいドライバ
  `compatible = "zmk,behavior-runtime-hold-tap"` を提供します。判定ロジックは標準と同一で、
  調整値（flavor やタイミング）を RAM 上に置いた点だけが異なります。
- `<behaviors/runtime_hold_tap.dtsi>` をインクルードすると、標準の `&lt` / `&mt` がこのドライバに切り替わります。
  ノード名・ラベル・display-name は変わらないので、Studio が保存したキーマップやビヘイビアIDはそのまま使えます。
- 値は [zmk-feature-custom-settings](https://github.com/cormoran/zmk-feature-custom-settings) に
  サブシステム `rt_holdtap` として登録され、フラッシュに保存されます。

> **注意:** 1台のキーボードで標準ドライバ（`zmk,behavior-hold-tap`）と混在させることはできません
> （両方がキーイベントを横取りし合うため）。混在しているとビルドエラーになります。

## 変更できる項目（ホールドタップ1つごと）

キーは `<項目>@<ラベル>` 形式です。ラベルは `runtime-settings-label` → `display-name` → ノード名の順に決まります
（例: `flavor@Layer-Tap`, `tapping_term_ms@Alpha Mod-Tap`）。

| キー | devicetree プロパティ | 型 | 内容 |
| --- | --- | --- | --- |
| `flavor` | `flavor` | 選択肢 | hold-preferred / balanced / tap-preferred / tap-unless-interrupted |
| `tapping_term_ms` | `tapping-term-ms` | 整数 (1–10000) | 長押しと判定されるまでの時間 |
| `quick_tap_ms` | `quick-tap-ms` | 整数 (-1–10000) | 同じキーを直前にタップしていたら必ずタップ扱いにする時間（-1 で無効） |
| `prior_idle_ms` | `require-prior-idle-ms` | 整数 (-1–10000) | 直前の打鍵からこの時間以内なら必ずタップ扱い（-1 で無効） |
| `retro_tap` | `retro-tap` | bool | 他キーを押さずに長押しして離したらタップを送る |
| `trigger_on_release` | `hold-trigger-on-release` | bool | 位置指定ホールドの判定を「離したとき」に行う |
| `hold_while_undecided` | `hold-while-undecided` | bool | 判定前からホールド側を押しておく |
| `undecided_linger` | `hold-while-undecided-linger` | bool | 上記でタップになってもホールドを離さずに残す |
| `trigger_positions` | `hold-trigger-key-positions` | 文字列 | 長押しを許可するキー位置。`"5-9, 15-19, 32"` のようにカンマ区切り・範囲指定可。空で無効 |
| `ignore_positions` | `ignore-key-positions` | 文字列 | 判定に使わないキー位置（同じ書式） |

`hold-on-pointer-move = <N>;` を書くと、判定前にトラックボール等が N カウント動いた時点で長押しに確定します（devicetree のみ・実行時設定なし）。
`hold-while-undecided` と長い `tapping-term-ms`、存在しないキー位置だけを並べた `hold-trigger-key-positions`（他のキーは必ず単押し）と組み合わせると、
「押しながらボールを動かしたときだけスクロールレイヤー、それ以外は必ず文字」というキーを作れます。

キー位置の一覧が長く、文字列にすると `CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE`（最大64バイト）に収まらない場合は、
`hold-trigger-key-positions-text = "5-9, 15-19, 25-29";` のように範囲表記の既定値を併記してください（`ignore-key-positions-text` も同様）。

devicetree に書いた値が既定値です。DYA Studio のセクション「Reset」、または各項目の既定値ヒントで devicetree の値に戻せます。
値を変えると即座に反映され、「Save」で再起動後も保持されます。

## 使い方

`config/west.yml`:

```yaml
    - name: zmk-feature-runtime-holdtap
      remote: <lionexile-cpu の remote>
      revision: <SHA>
```

モジュールは **projects リストの最後のほう**（他の機能モジュールより後）に置いてください。
同じ `position_state_changed` を扱う他モジュール（runtime-combo 等）との処理順が、標準の hold-tap と同じになります。

キーマップ（`behaviors.dtsi` の後）:

```c
#include <behaviors.dtsi>
#include <behaviors/runtime_hold_tap.dtsi>   // &lt / &mt を切り替え

/ {
    behaviors {
        hm: home_row_mod {
            compatible = ZMK_RUNTIME_HOLD_TAP_COMPATIBLE;  // = "zmk,behavior-runtime-hold-tap"
            #binding-cells = <2>;
            flavor = "tap-preferred";
            tapping-term-ms = <200>;
            bindings = <&kp>, <&kp>;
            display-name = "Home Row Mod";
        };
    };
};
```

モジュールが無い環境でも同じキーマップを使いたい場合は `__has_include` で分岐できます:

```c
#if __has_include(<behaviors/runtime_hold_tap.dtsi>)
#include <behaviors/runtime_hold_tap.dtsi>
#else
#define ZMK_RUNTIME_HOLD_TAP_COMPATIBLE "zmk,behavior-hold-tap"
#endif
```

セントラル側（または非分割）の `.conf`:

```conf
CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS=y   # 保存 + DYA Studio 表示
# 前提: CONFIG_ZMK_CUSTOM_SETTINGS=y, CONFIG_ZMK_CUSTOM_SETTINGS_STUDIO_RPC=y
```

ドライバ本体（`CONFIG_ZMK_RUNTIME_HOLD_TAP`）は `zmk,behavior-runtime-hold-tap` のノードがあれば自動で有効になります
（分割キーボードのペリフェラル側ではビルドされません。標準の hold-tap と同じです）。

### 制約

- ラベルは最長 15 文字（設定キー/保存名の長さ制限）。長い display-name の場合は `runtime-settings-label = "HRM";` のように短いラベルを指定してください。超えるとビルドエラーで知らせます。
- ラベルに `/` は使えません。ラベルはインスタンス間で一意にしてください。
- ラベル（display-name）を変えると保存済みの値は引き継がれません。
- キー位置リストは `CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE`（既定64）文字まで。範囲指定 `a-b` を使うと短く書けます。

| Kconfig | 既定 | 内容 |
| --- | --- | --- |
| `CONFIG_ZMK_RUNTIME_HOLD_TAP` | DT に応じて y | ドライバ本体 |
| `CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS` | n | custom-settings への登録（保存・Studio 表示） |
| `CONFIG_ZMK_RUNTIME_HOLD_TAP_MAX_HELD` | 10 | 同時に押せるホールドタップ数 |
| `CONFIG_ZMK_RUNTIME_HOLD_TAP_MAX_CAPTURED_EVENTS` | 40 | 判定待ち中に保持するイベント数 |

---

## English

A drop-in replacement for ZMK's hold-tap driver whose parameters can be changed **at runtime** and are
persisted through [zmk-feature-custom-settings](https://github.com/cormoran/zmk-feature-custom-settings)
(subsystem `rt_holdtap`), so they show up in DYA Studio's *Advanced Settings*.

- New compatible `zmk,behavior-runtime-hold-tap` (same properties as `zmk,behavior-hold-tap`, plus the optional
  `runtime-settings-label`). The decision logic is copied verbatim from ZMK's `behavior_hold_tap.c`
  (cormoran/zmk `e5c9b69`); only the tunables moved to RAM.
- `#include <behaviors/runtime_hold_tap.dtsi>` (after `<behaviors.dtsi>`) switches the built-in `&lt` and `&mt` to
  the new driver. Node names / display names are unchanged, so behavior local IDs and Studio-saved keymaps stay valid.
- Every hold-tap of a keyboard must use this driver; mixing it with the stock compatible fails the build on purpose.
- Per instance, the settings `flavor`, `tapping_term_ms`, `quick_tap_ms`, `prior_idle_ms`, `retro_tap`,
  `trigger_on_release`, `hold_while_undecided`, `undecided_linger`, `trigger_positions` and `ignore_positions`
  are registered as `<field>@<label>` where label = `runtime-settings-label`, else `display-name`, else the node name
  (max 15 chars, no `/`). Position lists are strings such as `"5-9, 15-19, 32"`; empty disables.
- Devicetree values are the defaults; custom-settings *Reset* restores them. Edits apply immediately; *Save* persists.
- Enable `CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS=y` on the central (requires `CONFIG_ZMK_CUSTOM_SETTINGS` and, for
  Studio, `CONFIG_ZMK_CUSTOM_SETTINGS_STUDIO_RPC`). The driver itself is enabled automatically and, like the stock
  hold-tap, only built on the central / non-split side.
- Place the module late in `west.yml` (after other feature modules) so its event listener keeps the same relative
  order the stock hold-tap listener had.

License: MIT (derived from ZMK).
