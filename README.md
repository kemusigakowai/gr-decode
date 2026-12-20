# gr-decode

RCNP Grand Raiden（GR）の NestDAQ 生データ（`.dat`）を変換・解析するための C++17 ツール兼ライブラリです。生データから中間形式（`.grd`）、統一 ROOT ファイル（`.root`）、Tamii 形式（`.bld`）を作成でき、VDC の X–t 校正や焦点面のエネルギー分解能評価、実験中のオンライン監視にもそのまま使えます。

## 特徴

- **単一の統一 `.root` 形式**：独自 ROOT クラスを使わず、素の CERN ROOT（6.20 以降、Zstandard 対応）でそのまま開けます。既定は 1 イベント 1 行の固定長テーブル（`tree`）＋焦点面スペクトル（`focal_x`）＋標準ヒストグラム群（`hist/`）で、`--all-tracks` や `--full` で詳細配列も追加できます。
- **経路非依存**：`.dat → .root` と `.dat → .grd → .root`（および `.bld` 出力・`eval`）で結果が一致します。
- **軽量な依存関係**：コア（`.grd` / `.bld` / `xt` / C++17 API）の外部依存は **Zstandard（`libzstd`）のみ** です。ROOT・ZeroMQ・Artemis はすべて任意です。
- **段階別に使える C++17 API**：`.root` を作らずに、設定読み込み・`.dat`/`.grd` 読み込み・物理解析の各段階を自分の C++17 プログラムへ直接組み込めます（ヘッダオンリー `<gr/decode.hpp>`・単一ヘッダ生成・CMake `gr::header_only` / `gr::core` 対応）。
- **Artemis 互換ツール**：Artemis 導入環境で `-DGR_ENABLE_ARTEMIS=ON` を指定すると、全 37 ブランチの Artemis 互換 `.root` を生成する `gr-decode-artemis`、および既存ヒストグラム定義 YAML を JSROOT 表示するオンラインモニター（`gr-decode online`）を利用できます。

## データ変換の流れ

```text
.dat / .grraw ──▶ .grd ──▶ .root（統一 ROOT 形式）
                   │   ├──▶ .bld（Tamii BLD1+MT、出力専用）
                   │   └──▶ Artemis .root（tools/artemis/gr-decode-artemis、任意）
                   └──────▶ C++17 API（.root なしで直接解析）
```

## インストールガイド

### 1. 必要な環境・パッケージ

- **必須**：C++17 コンパイラ（GCC 9+ / Clang 10+）、CMake 3.20 以降、`Zstandard` 開発ライブラリ（`libzstd`）
- **任意**（導入済みなら自動で有効化）：
  - 統一 `.root` 出力・`eval`：CERN ROOT（6.20 以降、Zstd 対応）
  - 軽量オンライン監視：ZeroMQ（`libzmq`）
  - Artemis 互換出力・Artemis オンライン監視：Artemis（`TARTSYS` 環境変数、`arthist`・ROOT `RHTTP`・`redis-cli`）

Ubuntu / Debian での導入例：

```bash
# 最小構成（.grd / .bld / xt / C++17 API）
sudo apt-get update
sudo apt-get install -y build-essential cmake libzstd-dev

# 軽量オンライン監視も使う場合
sudo apt-get install -y libzmq3-dev
```

### 2. 取得・ビルド・インストール

**ふつうは CMake オプションを書く必要はありません。** ROOT と ZeroMQ は環境に導入されていれば自動で有効になります。

```bash
git clone https://github.com/kemusigakowai/gr-decode.git
cd gr-decode

# 1) 通常のビルド（ROOT・ZeroMQ は自動検出）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure

# 2) インストール（bin/・lib/・include/・share/ が自動生成されます）
cmake --install build --prefix "$HOME/.local/gr-decode"
```

用途を変えたい場合は、`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` に次のオプションを追加してください。

| 用途 | 追加するオプション |
|---|---|
| 通常の解析（既定） | なし |
| Artemis 互換出力・オンライン監視も使う（`TARTSYS` 設定済み） | `-DGR_ENABLE_ARTEMIS=ON` |
| 最小構成（ROOT・ZeroMQ を使わない） | `-DGR_ENABLE_ROOT=OFF -DGR_ENABLE_ONLINE=OFF` |

- `AUTO`（既定）＝入っていれば有効・なければ省略、`ON`＝必須（なければエラー）、`OFF`＝無効です。
- メモリ 8 GB 以下の環境（WSL など）で ROOT / Artemis 付きビルドをするときは `-j2`〜`-j4` 程度に抑えると安全です。全オプションと依存関係の詳細は [`docs/index.html#build`](docs/index.html#build) を参照してください。

### 3. 環境の有効化と動作確認

インストール先の `bin/thisgrdecode.sh` を Bash で読み込みます（毎回自動で有効にしたい場合は `~/.bashrc` に同じ 1 行を追記してください）。

```bash
source "$HOME/.local/gr-decode/bin/thisgrdecode.sh"

# 動作確認
gr-decode --version
gr-decode config
# Artemis 対応版の場合
gr-decode-artemis --help
```

- `source bin/thisgrdecode.sh` により、`PATH`・共有ライブラリ・CMake パッケージ検索パスおよび `GR_DECODE_PREFIX` / `GR_DECODE_DATADIR` が設定されます（再読み込みしてもパスは重複しません）。
- **同梱の E616 既定校正**：`calib/e616/` が `$GR_DECODE_DATADIR/calib/e616` にインストールされ、`--calib`・`GR_CALIB`・`./calib.conf`・`gr-decode config set-calib` のいずれも未指定のときに既定校正（`source: bundled`）として自動参照されます。
- **別ディレクトリ・別マシンへの再配置**：`cmake --install` で出力したディレクトリ一式をそのままコピーし、移動先の `bin/thisgrdecode.sh` を `source` するだけで動作します（外部の ROOT・Artemis・ZeroMQ は移動先でも必要です。標準外のライブラリパスは `GR_DECODE_LIBRARY_PATH` や `~/.config/gr-decode/environment` で指定できます）。

## クイックスタート

`source "$HOME/.local/gr-decode/bin/thisgrdecode.sh"` を実行すると、同梱の E616 既定校正（`calib/e616`）が自動で有効になります。E616 のデータは追加設定なしでそのまま変換できます。

```bash
# 1. 生データを中間形式 (.grd) に変換する
gr-decode convert run008027.dat run8027.grd --jobs 4

# 2. Run 番号やイベント数を確認する
gr-decode inspect run8027.grd

# 3. 統一 ROOT ファイルを作成する
gr-decode convert run8027.grd run8027.root

# 4. 焦点面のエネルギー分解能を評価し、確認用の図を保存する
gr-decode eval run8027.root --auto-corr --holdout --plot res8027.pdf
```

別の実験の校正へ切り替える場合は、一度だけ登録してください（以降の `--calib` を省略できます）。

```bash
gr-decode config set-calib /path/to/my_calib/
```

独自に用意した `calib.conf` には `[detector]` セクションへ `vdc_id_offsets = 0, 192, 400, 592`（X1, U1, X2, U2 の順）の明記が必要です（詳細は [`docs/guide-config.html#vdc-id-offsets`](docs/guide-config.html#vdc-id-offsets)）。

## C++17 プログラムへの組み込み

`<gr/decode.hpp>` をインクルードし、`-lzstd` だけをリンクしてコンパイルできます（ROOT・`-pthread` 不要）。

```bash
g++ -O2 -std=c++17 -ffp-contract=off -Iinclude examples/analysis.cpp -lzstd -o analysis
```

単一ヘッダが必要な場合は `python3 scripts/single_header.py -o gr_decode.hpp` で生成できます。CMake からは `find_package(gr_decode CONFIG REQUIRED)` で `gr::header_only` または `gr::core` をリンクします。

## コマンド一覧

```text
gr-decode inspect <file...> [--full-scan] [--debug] [--jobs 1..8]
gr-decode convert <in> <out> [--calib <dir|conf>] [--xt <dir>] [--hbf <id>] [--all-tracks] [--full] [--salvage] [-f|--force] [--debug] [--jobs 1..8]
gr-decode xt <in...> <out_dir> [--calib <dir|conf>] [--method smoothed|integral|iterative] [-f|--force] [--debug] [--jobs 1..8]
gr-decode eval <in> [--calib <dir|conf>] [--thx <min:max>] [--y <min:max>] [--x <min:max>] [--corr <c1,c2> | --auto-corr] [--holdout] [--kev-per-mm <val>] [--plot <file.pdf|png|svg>] [--log <file.tsv>] [-f|--force] [--debug] [--jobs 1..8]
gr-decode online [--artemis [<zmq_endpoint>]] [--calib <dir|conf>] [--workdir <dir>] [--port <5955>] [--output <new.hist.root>]
gr-decode online --endpoint <zmq_endpoint> [--calib <dir|conf>] [--workdir <dir>] [--port <5955>] [--output <new.hist.root>]
gr-decode online --replay <in> --output <new.hist.root> [--calib <dir|conf>] [--workdir <dir>]
gr-decode online <zmq_endpoint> [--calib <dir|conf> | --no-calib] [--save <out.grraw>] [--port <8080>] [--pull] [--sampled] [-f|--force] [--debug]
gr-decode config [set-calib <dir|conf> | unset-calib]
```

## オンライン監視（2 モード）

- **軽量オンラインモニター**（ZeroMQ のみ・ROOT/Artemis 不要）：内蔵 HTTP ダッシュボード（既定ポート `8080`）でレート・効率・`focal_x` を表示し、`--save` で `.grraw` 保存もできます。`gr-decode online tcp://HOST:PORT` で起動します。
- **Artemis オンラインモニター**（Linux・ZeroMQ + ROOT `RHTTP` + Artemis `arthist`）：`ART_WORKDIR` 配下の YAML ヒストグラム定義を JSROOT（既定ポート `5955`）で表示します。校正は `--calib /path/to/e593.conf` を推奨します（未指定時は通常探索の後、フォールバックとして `GR_E593_CALIB` を参照）。

```bash
gr-decode online tcp://HOST:PORT                                # 軽量モード
gr-decode online --calib /path/to/e593.conf                     # Artemis モード（Redis 自動取得）
gr-decode online --artemis tcp://HOST:PORT --calib /path/to/e593.conf
gr-decode online --replay run008027.dat --output monitor.root   # オフライン再生（.dat/.grraw/.grd）
```

モード比較・手順・トラブルシューティングは [`docs/guide-online.html`](docs/guide-online.html) を参照してください。

## ドキュメント

- ユーザーマニュアル：[`docs/index.html`](docs/index.html)
  - コマンド一覧：[`docs/guide-cli.html`](docs/guide-cli.html)
  - 設定・`vdc_id_offsets`・環境変数：[`docs/guide-config.html`](docs/guide-config.html)
  - ROOT 出力・Artemis 全 37 ブランチ：[`docs/guide-outputs.html`](docs/guide-outputs.html)
  - オンライン監視・チュートリアル・トラブルシューティング：[`docs/guide-online.html`](docs/guide-online.html)
- C++17 API リファレンス：[`docs/api/index.html`](docs/api/index.html)（4 層 API の詳細仕様）

## ライセンス

[MIT License](LICENSE)
