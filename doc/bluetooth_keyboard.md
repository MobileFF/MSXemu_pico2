# Bluetooth キーボード（Pico 2 W のみ）

英語版: [bluetooth_keyboard_en.md](bluetooth_keyboard_en.md)

Raspberry Pi **Pico 2 W** に載せ替えると、USB キーボードに加えて Bluetooth キーボード（BLE と Bluetooth Classic の両方）が使えます。同じ作者の PB-1000 エミュレータ（PB-1000_emu_pico2）で動いている実装を移植したものです。

> 2026-11-30 に Pico 2 W 実機で、Bluetooth キーボードの認識・入力と、メガロムの読み込みを確認しました。無印の Pico 2 には無線チップがないため使えません。
>
> **注意**: 別のプロジェクト（PB-1000 エミュレータなど）で使っていた Pico 2 W に書き込むときは、内蔵フラッシュの `boot.py` もこのプロジェクトの `mp/boot.py` に置き換えてください（ファームウェアの書き込みでは `boot.py` は変わりません）。最初の実機確認では、古い `boot.py` のせいで 250MHz へのクロックアップが行われず、FPS が 40 前後に落ちました。2026-11-30 以降のファームウェアは `msx_app.run()` の最初でもクロックアップするので FPS は落ちませんが、シリアルに `[CLK] 150 -> 250 MHz (boot.py did not raise it)` と出たら `boot.py` が古いという印です。HDMI ブリッジの CS（GP28）を早めに HIGH にするプルアップは `boot.py` にしかありません。

## 1. ファームウェア

```bash
bash bldfrm_msx.sh pico2w      # → firmware/firmware_msx_pico2w.uf2
```

- 配線は `pico2` ターゲットと同じです（LCD・SD・HDMI ブリッジ・音声・ジョイスティック、USB キーボードは GP4/GP5 の PIO-USB）。Pico 2 W の無線チップが内部で使う GP23/24/25/29 は、このプロジェクトの配線では使っていません。
- USB キーボードも今まで通り使えます。両方つないだ場合は、2台の入力が合成されます。
- Pico 2 W のボード定義では、内蔵フラッシュのファイルシステムが 2.5MB です（Pico 2 は 3MB）。メガロムの XIP 用領域は、ファームウェアの末尾からファイルシステムの先頭までを実行時に計算するため、Pico 2 とほぼ同じ約 500KB が取れます。

## 2. 使い方

### ペアリング（GUI+F7 → Bluetooth）

1. GUI+F7 でメニューを開き、**Bluetooth** を選びます（Bluetooth を持つファームウェアでだけ表示されます）。
2. **Pair New Keyboard** を選び、キーボードをペアリングモードにします（多くは接続キーを 3 秒ほど長押し）。
3. 画面にパスキー（6桁）や PIN（4桁）が出たら、そのキーボードで入力して Enter を押します。
4. 「Paired: 〜」と出れば完了です。ESC でいつでも中止できます（ペアリング中は Bluetooth の接続を空けるため、ESC は USB キーボードから押してください。押さなくても 3 分でタイムアウトします）。

- 最大 4 台を Pico 本体のフラッシュ（`/bt_keyboards.json`）に記憶します。次回からはキーボードのキーを押せば自動で再接続します。
- 同時に接続できるのは 1 台です。
- 記憶したキーボードは、同じ画面の **Remove 〜** で削除できます。
- 一度ペアリングし直すたびにアドレスが変わるキーボード（例: Logitech Pebble Keys 2 K380s）は、同じ名前の古い登録を新しいものに置き換えます。

### msx.ini の設定

| キー | 値 | 既定 | 説明 |
| :--- | :--- | :--- | :--- |
| `bluetooth` | `on` / `off` | `on` | `off` にすると起動時に Bluetooth を始めない（メニューからペアリングしたときは、その時点で始まる） |
| `bt_pair_on_boot` | `on` / `off` | `off` | 起動時、ROM 選択画面の前にペアリング画面を開く。記憶済みのキーボードが 3 秒以内に接続したとき、またはペアリング画面中に接続したときは閉じる。USB キーボードを使わない場合向け |

記憶済みのキーボードがなく `bt_pair_on_boot=off` のときは、起動時に Bluetooth を始めません（無線チップとメモリを使わないため）。

## 3. しくみ

| ファイル | 役割 |
| :--- | :--- |
| `mp/bt_keyboard.py` | BLE（HID over GATT）キーボードの検索・接続・ペアリング・再接続と、記憶ファイルの管理。Classic 側の状態もここで追う |
| `mp/msx_bt_menu.py` | ランタイムメニューの Bluetooth 画面とペアリング画面 |
| `src/modbt_sm.c` | `bt_sm` モジュール。MicroPython の BTstack 版が応答しない Security Manager のイベント（Just Works / 数値比較の確認、パスキー表示）を処理し、ボンド情報を読み書きする |
| `src/modbt_classic.c` | `bt_classic` モジュール。Bluetooth Classic の HID ホスト（検索・接続・リンクキー管理・HID レポートの解読） |
| `src/usb_host_core.c` | `usb_host_core_inject_report()` / `usb_host.inject_report()`。Bluetooth のキー入力を USB キーボードのレポートと合成する |

キー入力は、USB キーボードと同じ 8 バイトのブートキーボードレポートとして `usb_host` に渡します。`usb_host.get_hid_report()`（と C 側の `usb_host_core_get_hid_report()`）が両方を合成して返すため、ゲーム（`msx_keymap.apply_hid_report()`）、各メニューのキー読み取り、GUI+F7/P/ESC などのホットキーは、どれも変更なしで Bluetooth キーボードを受け付けます。合成は、修飾キーを OR し、キーコードは USB 側を先に、Bluetooth 側の重複しないものを後ろに、6 個まで並べます。

Bluetooth は USB の初期化のあと、ROM 選択の前に始めます（`msx_app._start_bluetooth()`）。PIO-USB が pio0 の命令メモリの先頭にプログラムを置くため、無線チップの PIO SPI より先に初期化しておく必要があります。DMA は、PIO-USB が 15 番を固定で確保し、無線チップは空いている番号を確保するため、ぶつかりません。

## 4. メモリ

Pico 2 W のボード定義は、Pico 2 に比べて静的 RAM（.bss）を約 45KB 多く使います。内訳は、lwIP（WiFi 用 TCP/IP）が約 27KB、BTstack が約 14KB、CYW43 ドライバが約 3KB です。そのままでは GC ヒープが約 35KB になり、MicroPython のリンカスクリプトの下限（64KB）でリンクに失敗しました。そこで `pico2w` ビルドだけ、次の 2 点を変えています（`src/msx/micropython_msx.cmake` の 0b 節）。

1. **lwIP のバッファを最小に**: WiFi のモジュール（`network_cyw43.c`）が lwIP を必要とし、Bluetooth に要る CYW43 ドライバの初期化もそこにあるため、lwIP 自体は外せません。このエミュレータは WiFi を使わないので、`MEM_SIZE=1024`・`PBUF_POOL_SIZE=4` などで lwIP の最小構成にしています。
2. **GC ヒープの下限を 64KB から 40KB に**: MicroPython 共通の目安で、このプロジェクトの実際の必要量ではありません。frozen 化（[memory_usage.md](memory_usage.md) §9.7）以降、pico2 ではカートリッジ読み込み後も約 68KB が空いており、実際の常用は約 12KB です。チェックアウト側のリンカスクリプトは変えず、ビルドフォルダに作るコピーで下限だけ変えています。

結果（リンク後の `__GcHeapEnd - __GcHeapStart`）:

| ファームウェア | 静的 RAM | GC ヒープ |
| :--- | ---: | ---: |
| `pico2`（Bluetooth なし） | 390,812 B | 65,892 B |
| `pico2w`（BLE + Classic） | 415,276 B | 41,428 B |

2026-11-30 の実機（Pico 2 W、BLE キーボード接続、`ANTADV.ROM`）では、カートリッジ読み込み後の空きが 26,256 B、ゲーム中に `gc.collect()` した後も約 25KB 空いており、FPS は 59.8 でした。詳しい値は [memory_usage.md](memory_usage.md) §10 にあります。FPS の行の末尾の `mem:` で、ゲーム中の空き容量も見られます。

GC ヒープは `pico2` より約 24KB 少なくなります。ROM 読み込み用バッファや SD・メニューの描画バッファは C 側の静的領域にあり、Python のモジュールも frozen 化されているため、実行中に GC ヒープを大きく使う処理は多くありません。空き容量は、シリアルに出る `MEM after Bluetooth start: …` や `MEM after cart load: …` などの `log_mem()` の値で確認できます。`MemoryError` が出る場合は、Classic を外す（`micropython_msx.cmake` の `MSX_ENABLE_BT_CLASSIC` を OFF）などで減らす余地があります。

## 5. ライセンス

Pico 2 W 版ファームウェアには **BTstack**（Copyright (C) 2009 BlueKitchen GmbH、MicroPython の `lib/btstack`）がリンクされます。BTstack 自体のライセンスは非商用での再配布のみを認めていますが、Raspberry Pi Ltd が自社製品（Pico 2 W を含む）の利用者に、その製品で BTstack を使用・改変・配布する許諾を与えています（pico-sdk の `src/rp2_common/pico_btstack/LICENSE.RP`）。無印 Pico 2 版・RP2350-PiZero 版のファームウェアには BTstack は含まれません。
