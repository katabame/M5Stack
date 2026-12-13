# M5Stack 環境センサー（Homebridge 連携）

M5Stack Basic と ENV III ユニットで温度・湿度・気圧を測り、不快指数を計算して、Wi-Fi 経由で Homebridge に渡して「ホーム」アプリに表示します。

```
ENV III ──(Port A / I2C)── M5Stack ──(Wi-Fi / HTTP)── Homebridge ── 「ホーム」アプリ
```

- M5Stack は 10 秒ごとに測定し、画面に表示して、HTTP で JSON を返します。
- 画面には不快指数を、段階に応じた色の帯で表示します。
- 気圧の横に、直近 3 時間の気圧の上下を矢印と変化量で表示します。
- Homebridge は既存のプラグインで JSON を読み取ります。
- 「ホーム」アプリには気圧の種類がないため、気圧は照度センサーとして表示します（1015 hPa → 1015 ルクス）。
- ファームウェアは Wi-Fi 経由で書き換えられます（OTA）。

## 対応ハードウェア

| 項目 | 内容 |
|---|---|
| 本体 | M5Stack Basic / Gray / Fire（ESP32） |
| センサー | ENV III（SHT30 + QMP6988）。赤い Port A に接続 |
| Wi-Fi | 2.4GHz のみ |

温度と湿度は、初代 ENV（DHT12）、ENV II / III（SHT30）、ENV IV（SHT40）を自動で判別します。気圧は ENV III（QMP6988）にだけ対応しています。

## ファイル構成

| パス | 内容 |
|---|---|
| `src/main.cpp` | ファームウェア本体 |
| `platformio.ini` | ビルド設定。`m5stack`（USB 書き込み）と `ota`（Wi-Fi 書き込み）の 2 つ |
| `ota.ini` | OTA のパスワードと M5Stack のアドレス。**人に渡さない・公開しない** |
| `backup/original-flash.bin` | 最初に書き込む前の本体の中身（16MB）。以前の Wi-Fi パスワードなどを含む可能性があるので、人に渡さない |
| `.venv/` | PlatformIO を入れた Python 仮想環境 |

## 使い方

### 普段の確認

M5Stack の画面には、上から温度（例: 23.6°C）・湿度・気圧と気圧の上下、不快指数の帯、アクセス先の URL が表示されます。

```bash
curl http://192.168.0.149/
# {"temperature":23.6,"humidity":45.6,"discomfort":69.5,"pressure":1019.0,"pressure_change_3h":-1.2}
```

| キー | 内容 |
|---|---|
| `temperature` | 温度（℃） |
| `humidity` | 湿度（%RH） |
| `discomfort` | 不快指数 |
| `pressure` | 気圧（hPa） |
| `pressure_change_3h` | 直近 3 時間の気圧の変化量（hPa）。起動後 1 時間はありません |

| 状態 | HTTP の応答 |
|---|---|
| 正常 | `200`。上の JSON（気圧が読めないときは `pressure` が省かれます） |
| 温度・湿度センサーが読めない | `503`。本文は `sensor error`（Homebridge 側で「応答なし」扱いになります） |

### ファームウェアを書き換える（OTA）

`src/main.cpp` を変更したら、次のコマンドで Wi-Fi 経由で書き込みます。M5Stack は書き込み後に自動で再起動します（約 25 秒）。

```bash
cd ~/Develop/M5Stack
.venv/bin/pio run -e ota -t upload
```

- 書き込み先は `ota.ini` の `host` です。M5Stack の IP アドレスが変わったら書き換えてください。
- パスワードはビルド時にファームウェアへ埋め込まれ、書き込むときの認証にも同じ `ota.ini` の値が使われます。そのため `ota.ini` のパスワードを変えると、本体にはまだ古いパスワードが入っているので、OTA では書き込めません（`401` になります）。パスワードを変えたら、一度 USB で書き込んでください。
- パスワードは暗号化されずに家庭内 LAN を流れます。

### USB で書き込む

Wi-Fi につながらなくなったときや、起動しないファームウェアを書き込んでしまったときは、USB で書き直します。

1. M5Stack を USB で PC につなぎます（データ転送に対応したケーブルを使います）。
2. 別のターミナルで、シリアルポートに権限を付けます。USB を抜き挿しすると元に戻ります。

   ```bash
   sudo setfacl -m u:$USER:rw /dev/ttyACM0
   ```

3. 書き込みます。

   ```bash
   .venv/bin/pio run -e m5stack -t upload --upload-port /dev/ttyACM0
   ```

起動ログを見るときは `.venv/bin/pio device monitor` を使います（終了は `Ctrl+C`）。

## Wi-Fi の設定

保存済みの Wi-Fi に 60 秒つながらないと、M5Stack が設定用のアクセスポイントを立てます。

1. スマホの Wi-Fi 設定で `m5stack-env` に接続します。パスワードは M5Stack の画面に出る 8 桁の数字です（起動のたびに変わります）。
2. `http://192.168.4.1/` を開き、「Configure WiFi」から自宅の Wi-Fi を選んでパスワードを入力します。
3. 画面が測定値の表示に変わったら完了です。設定は本体に保存されます。

設定しないまま 5 分たつと再起動し、保存済みの Wi-Fi への接続からやり直します。停電でルーターの起動が遅れた場合も、ルーターが起きれば自動でつながります。

### 接続のしくみ

自宅には同じ SSID の 2.4GHz の電波が 2 つあり、M5Stack はそのうち片方にしかつながりません。そのため、起動時に周囲の電波を探し、同じ SSID の電波を 1 つずつ試します。起動からつながるまで約 12 秒かかるのはこのためです。

使用中に切れた場合は 10 秒ごとに再接続を試み、2 分以上つながらないと再起動して電波を探し直します。

## Homebridge の設定

Homebridge は別の機器で動いています。次の 2 つのプラグインをインストールし、`config.json` に設定を追加して再起動します。

| プラグイン | 用途 |
|---|---|
| `homebridge-http-temperature-humidity-sensor` | 温度・湿度 |
| `homebridge-http-sensors-switches` | 気圧（照度センサーとして表示）。Node.js 22.12 以降の 22 系、24 系、26 系が必要 |

`"accessories": [ ]` の中に追加します。

```json
{
  "accessory": "HttpTemperatureHumiditySensor",
  "name": "M5Stack",
  "url": "http://192.168.0.149/",
  "refresh": 30,
  "manufacturer": "M5Stack",
  "model": "ENV",
  "serial": "m5stack-env"
}
```

`"platforms": [ ]` の中に追加します。

```json
{
  "platform": "HttpSensorsAndSwitches",
  "name": "HttpSensorsAndSwitches",
  "devices": [
    {
      "deviceType": "LightSensor",
      "deviceID": "m5stack-env-pressure",
      "deviceName": "気圧",
      "deviceManufacturer": "M5Stack",
      "deviceModel": "ENV III",
      "deviceSerialNumber": "m5stack-env-pressure",
      "urlStatus": "http://192.168.0.149/",
      "updateInterval": 60000,
      "paramNameCurrentAmbientLightLevel": "pressure"
    }
  ]
}
```

M5Stack の IP アドレスが変わると読み取れなくなります。ルーターの DHCP 設定で、M5Stack の MAC アドレスに `192.168.0.149` を固定で割り当ててください（MAC アドレスはルーターの接続機器一覧で `m5stack-env` を探すとわかります）。

## 気圧の上下

10 秒ごとの気圧を 10 分ごとに平均して記録し、直近 3 時間の変化量から判定します。画面では気圧の右に矢印と変化量（例: `↘ -1.2`）を表示します。

| 3 時間の変化量 | 矢印 | 色 |
|---|---|---|
| +2.0 hPa 以上 | ↑（急上昇） | 橙 |
| +0.7〜+2.0 hPa 未満 | ↗（上昇） | 黄 |
| −0.7 hPa より大きく +0.7 hPa 未満 | →（横ばい） | 白 |
| −2.0 hPa より大きく −0.7 hPa 以下 | ↘（下降） | 水色 |
| −2.0 hPa 以下 | ↓（急下降） | 青 |

上昇（天気が回復しやすい）は暖色、下降（崩れやすい）は寒色にしています。

- 履歴は本体のメモリーにだけあり、再起動（OTA での書き換えを含む）で消えます。
- 起動後 1 時間は矢印を出しません。1〜3 時間の間は、たまった分の変化を 3 時間あたりに換算して表示します。
- 気圧が下がると天気が崩れやすく、上がると回復しやすいと言われます。

判定の処理は `src/pressure_trend.h` にあり、Arduino に依存しないので PC 上でもテストできます。

## 不快指数

温度 T（℃）と湿度 H（%）から、次の式で計算します。

```
DI = 0.81T + 0.01H(0.99T − 14.3) + 46.3
```

画面の帯の色と表示は、日本で一般的な 8 段階の区分に合わせています。

| 不快指数 | 表示 | 帯の色 |
|---|---|---|
| 55 未満 | 寒い | 青 |
| 55〜60 未満 | 肌寒い | 水色 |
| 60〜65 未満 | 何も感じない | 青緑 |
| 65〜70 未満 | 快い | 緑 |
| 70〜75 未満 | 暑くない | 黄緑 |
| 75〜80 未満 | やや暑い | 黄 |
| 80〜85 未満 | 暑くて汗が出る | 橙 |
| 85 以上 | 暑くてたまらない | 赤 |

温度・湿度が読めないときは、灰色の帯に `--` と表示します。

## 測定精度（ENV III）

| 項目 | センサー | 精度 | 補足 |
|---|---|---|---|
| 温度 | SHT30 | ±0.2℃ | 0〜60℃ |
| 湿度 | SHT30 | ±2%RH | 10〜90%RH |
| 気圧（絶対値） | QMP6988 | ±1hPa | |
| 気圧（変化量） | QMP6988 | ±0.04hPa | 同じセンサーで比べたときの差。最高精度モードでの値 |

- 気圧は**現地気圧**です。天気予報の気圧は海面の高さに換算した値で、標高 10m ごとに約 1.2hPa 高くなります。
- 気圧の測定設定は最高精度モードより軽いため、値が少し揺れます。
- 「ホーム」アプリでは湿度が整数で表示されます。
- M5Stack 本体は動作中に温まるので、ENV III はケーブルの長さいっぱいまで本体から離して置きます。

## 困ったとき

| 症状 | 確認すること |
|---|---|
| 画面に `Sensor not found` | ENV III が赤い Port A に挿さっているか |
| 画面に `Wi-Fi setup` が出たまま | 上の「Wi-Fi の設定」の手順で設定し直す |
| `/dev/ttyACM0` が見つからない | 充電専用ケーブルでないか。USB-A→USB-C のケーブルにする。PC 本体のポートに直接挿す |
| OTA で `401` になる | `ota.ini` のパスワードが本体のものと違う。USB で書き込み直す |
| OTA で接続できない | M5Stack の IP アドレスが `ota.ini` の `host` と一致しているか |

### 最初の状態に戻す

`backup/original-flash.bin` は、このファームウェアを書き込む前の本体の中身です。USB で次のように書き戻せます。

```bash
.venv/bin/pio pkg exec -p tool-esptool -- esptool --port /dev/ttyACM0 --baud 921600 write-flash 0 backup/original-flash.bin
```

## 環境を作り直す

PC を替えたときなどは、次の手順で準備します。

```bash
cd ~/Develop/M5Stack
python3 -m venv .venv
.venv/bin/pip install platformio
```

`ota.ini` がない場合は、次の内容で作ります。パスワードは 16 進数の英数字にしてください（記号を使うとビルドで壊れることがあります）。

```ini
[ota]
host = 192.168.0.149
password = ここにパスワード
```

ランダムなパスワードは `python3 -c "import secrets; print(secrets.token_hex(16))"` で作れます。
