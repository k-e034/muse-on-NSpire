# muse-on-NSpire

TI-Nspire CX CAS を、Meta の Muse に話しかけるための画面とキーボードにするプロジェクトです。
電卓で打った文が Muse に届き、Muse の返事が電卓の画面に表示されます。

```
TI-Nspire CX CAS ──ドックコネクタの UART──▶ Seeed XIAO ESP32S3 ──Wi-Fi──▶ Muse
 （nspire-term / Ndless）                    （Muse Gadget SDK のファームウェア）
```

- 電卓側は [Ndless](https://github.com/ndless-nspire/Ndless) 上で動く小さなプログラム `nspire-term` です
- ESP32-S3 側は [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) のファームウェアに、
  電卓とのやり取りを足したものです。電卓から来た行を Muse へのチャットとして送り、返事を電卓に返します。
  Muse からは `nspire.show` コマンドで電卓に文字を出すこともできます

## 動作を確かめた環境

| | |
|---|---|
| 電卓 | TI-Nspire CX CAS（初代 CX、OS 4.5.5.79）＋ Ndless r2023 |
| マイコン | Seeed XIAO ESP32S3（フラッシュ 8MB・PSRAM 8MB） |
| SDK | Muse Gadget SDK `a5f809f`、ESP-IDF v6.0.3 |

## 配線

電卓の底面のドックコネクタと XIAO を 3 本でつなぎます。どちらも 3.3V 系なので、レベル変換は要りません。

| 電卓のドックコネクタ | XIAO ESP32S3 |
|---|---|
| 23 番（電卓の TX） | D5（GPIO6） |
| 24 番（電卓の RX） | D4（GPIO5） |
| 5 番（GND） | GND |

ピン番号は、電卓を裏返してコネクタを下にしたとき、**右端が 1 番**です
（[hackspire](https://hackspire.org/Hardware/) には「左端」とありますが、実機では右端でした）。
hackspire の表は CX II のものですが、23・24・5 番の役割が初代 CX CAS でも同じであることを、
電卓の起動ログを読んで確かめました。通信は 115200bps、8N1 です。

## やり取りの形式

1 行が 1 つのメッセージです。

| 向き | 行 | 意味 |
|---|---|---|
| 電卓 → ESP32 | `@U 本文` | ユーザーの発言。Muse へのチャットになります |
| 電卓 → ESP32 | `@I` | 入力中です。この間、ESP32 は電卓への送信を止めます |
| 電卓 → ESP32 | `@Q` | nspire-term の終了 |
| 電卓 → ESP32 | `@A` | 直前の `@M` を描き終えました。次の行を送ってください |
| ESP32 → 電卓 | `@M 本文` | 表示する行（ASCII、52 桁で折り返し済み） |

電卓の TX には OS 自身のログも流れるので、ESP32 は `@` で始まる行だけを扱います。

## 作り方

### 電卓側（`calc-term/`）

Ndless SDK を用意して `make` すると `nspire-term.tns` ができます。電卓に転送して、Ndless を有効にした状態で開きます。

### ESP32-S3 側（`firmware/`）

`firmware/muse-gadget-sdk.patch` を、Muse Gadget SDK の `a5f809f` に当てます。
`nspire_link.c` / `nspire_link.h`、XIAO ESP32S3 用のボード設定、Muse 向けの説明書きがすべて含まれています
（`firmware/main/` と `firmware/devices/` は、読みやすいように同じものを置いたものです）。

```bash
git clone https://github.com/facebookincubator/muse-gadget-sdk.git
cd muse-gadget-sdk
git checkout a5f809f
git apply /path/to/muse-on-NSpire/firmware/muse-gadget-sdk.patch
cd esp32
idf.py -B build-seeed-xiao-s3 -DIDF_TARGET=esp32s3 \
  -DSDKCONFIG=build-seeed-xiao-s3/sdkconfig \
  "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;devices/sdkconfig.seeed-xiao-s3" build flash
```

書き込んだ後、`tools/set_token.py` で Muse Gadgets SDK のトークンを設定し（入力した文字は画面に出ません）、
Muse アプリからペアリングします。

## そのほかのファイル

| | |
|---|---|
| `tools/pc-parrot.py` | ESP32 の役を PC で代わりに行う、おうむ返し役です。`test/uart-bridge` と組み合わせて、電卓との往復だけを試せます |
| `test/uart-bridge/` | XIAO を USB と電卓の UART の橋渡しにするファームウェアです。電卓の起動ログを読むのに使いました |
| `test/cdc-probe/` | XIAO を単純な USB CDC 機器にするファームウェアです。Lua の `asi` で USB 接続を試したときのものです |

## 分かったこと

- **USB での接続はあきらめました。** 電卓の Lua（`asi`）は、PC 版のソフトでは普通の CDC 機器も認識しましたが、
  電卓本体は OTG でつないでも USB の電源を出しませんでした
- **Muse の返事の行には、自分の発言の ID が入っていません。** `/chat/subscribe` の返事の `reply_to_message_id` には、
  返事自身の ID が入っています。そこで、自分の発言（`message.user`）の直後に始まる返事を、完了まで集めています
- **電卓の UART の受信バッファは小さいです。** 電卓は行を描いている間（画面のスクロールを含みます）UART を読めないので、
  その間に次の行が届くと文字がまとまって抜けました。今は、電卓が 1 行描き終えるたびに `@A` を返し、
  ESP32 はそれを待ってから次の行を送ります（行の中は 12 バイトずつ 10 ミリ秒の間を空けて送ります）。
  通信速度を下げても、描いている間に届く量は変わらないので、この問題は直りません
- 入力中に ESC を押すと、nspire-term を終了します
- Ndless の常駐は、初代 CX の OS 4.5.5 では対応していないため、電卓を再起動したらインストーラーを開き直す必要があります

## 注意

非公式の個人プロジェクトです。Texas Instruments、Meta とは関係ありません。
`firmware/muse-gadget-sdk.patch` は Apache License 2.0 の Muse Gadget SDK に対する変更です。
