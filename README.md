# gr-decode

RCNP Grand Raiden（GR）向けの C++17 データ変換・物理解析ツールチェーンおよびライブラリです。NestDAQ の生データ（`.dat`）から、中間形式（`.grd`）、解析用の統一 ROOT ファイル（`.root`）、Tamii 形式（`.bld`）を作成できます。VDC の X–t 校正、焦点面のエネルギー分解能評価、実験中のオンライン監視も 1 本のコマンドで行えます。

## 特徴

- **単一の統一 `.root` 形式**：独自 ROOT クラスを使わず、素の CERN ROOT（6.20 以降、Zstandard 対応）でそのまま開けます。既定は 1 イベント 1 行の固定長テーブル（`tree`）＋焦点面スペクトル（`focal_x`）＋標準ヒストグラム群（`hist/`）で、`--all-tracks` や `--full` で詳細配列も追加できます。
- **経路非依存**：`.dat → .root` と `.dat → .grd → .root`（および `.bld` 出力・`eval`）で結果が一致します。
- **軽量な依存関係**：コア（`.grd` / `.bld` / `xt` / C++17 API）の外部依存は **Zstandard（`libzstd`）のみ** です。ROOT・ZeroMQ・Artemis はすべて任意です。
- **深い C++17 API**：`.root` を作らずに、設定読み込み・`.dat`/`.grd` 読み込み・物理解析の各段階を自分の C++17 プログラムへ直接組み込めます（ヘッダオンリー `<gr/decode.hpp>`・単一ヘッダ生成・CMake `gr::header_only` / `gr::core` 対応）。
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

用途に合わせて、最初の `cmake -S . -B build ...` にオプションを足すのは次の 2 パターンだけです：

| やりたいこと | 最初の `cmake` コマンド |
|---|---|
| **通常の解析**（まずはこれ） | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` |
| **Artemis 互換出力・オンライン監視も使う**（`TARTSYS` 設定済み） | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DGR_ENABLE_ARTEMIS=ON` |
| **最小構成**（ROOT・ZeroMQ を使わない） | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DGR_ENABLE_ROOT=OFF -DGR_ENABLE_ONLINE=OFF` |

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

校正を使う場合は、校正ディレクトリの `calib.conf` または指定する設定ファイルの `[detector]` に、X1、U1、X2、U2 の順で VDC 通し ID の開始値を明記してください。旧設定には次の 1 行を追加します。

```ini
vdc_id_offsets = 0, 192, 400, 592
```

GR の 4 面・800 本の構成は固定です。`gr.map` は従来どおり各面の 0 始まりのワイヤ番号で記述します。

```bash
# 0. 既定の校正ディレクトリを一度だけ登録する（以降の --calib を省略可）
gr-decode config set-calib calib/

# 1. 生データを中間形式 (.grd) に変換する
gr-decode convert run008027.dat run8027.grd --jobs 4

# 2. Run 番号やイベント数を確認する
gr-decode inspect run8027.grd

# 3. 統一 ROOT ファイルを作成する
gr-decode convert run8027.grd run8027.root

# 4. 焦点面のエネルギー分解能を評価し、確認用の図を保存する
gr-decode eval run8027.root --auto-corr --holdout --plot res8027.pdf
```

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
gr-decode online [--artemis [<zmq_endpoint>]] [--workdir <dir>] [--calib <dir|conf>] [--port <5955>] [--output <new.hist.root>]
gr-decode online --replay <input.dat> --output <new.hist.root> [--workdir <dir>] [--calib <dir|conf>]
gr-decode online <zmq_endpoint> [--calib <dir|conf> | --no-calib] [--save <out.grraw>] [--port <8080>] [--pull] [--sampled] [-f|--force] [--debug]
gr-decode config [set-calib <dir|conf> | unset-calib]
```

## E593 用の Artemis オンラインモニター

Linux で ZeroMQ・ROOT・Artemis を有効にし、ROOT の RHTTP と Artemis の arthist が利用できる場合、`gr-decode online` から E593 のモニターを起動できます。CLI はこのモードを選んだときだけ `gr-decode-artemis-online` を起動します。

```bash
# 使用する E593 のヒストグラム定義と校正に合わせて設定
export ART_WORKDIR=/path/to/artemis/user/online
export GR_E593_CALIB=/path/to/e593.conf
# 配信先を Redis（vmeserver1:6379 DB 0, GR_FS/dqm/0）から自動取得
gr-decode online

# 配信先を手動指定（Redis を使わない）
gr-decode online --artemis tcp://HOST:PORT
gr-decode online --endpoint tcp://HOST:PORT --port 5956 --output monitor.root

# 保存済みファイルから同じヒストグラムを生成（HTTP・Redis なし）
gr-decode online --replay run008027.dat --output monitor.root
```

- `--workdir`（既定：`ART_WORKDIR`）配下の `hist/gr/basic.hist.yaml`・`hist/gr/correlations.hist.yaml` と `MWDCCalibHists` を JSROOT（既定 `http://127.0.0.1:5955/`）で表示します。`resetAllHistogram` で分布をクリアできます。
- 従来の軽量 HTTP ダッシュボード（既定ポート `8080`、生データ保存 `--save`・`--pull`・`--no-calib` 対応）は `gr-decode online tcp://HOST:PORT` で起動します。
- 3 つのモード比較・チュートリアル・トラブルシューティングは [`docs/guide-online.html`](docs/guide-online.html) を参照してください。

## ドキュメント

- ユーザーマニュアル：[`docs/index.html`](docs/index.html)
  - コマンド一覧：[`docs/guide-cli.html`](docs/guide-cli.html)
  - 設定・`vdc_id_offsets`・環境変数：[`docs/guide-config.html`](docs/guide-config.html)
  - ROOT 出力・Artemis 全 37 ブランチ：[`docs/guide-outputs.html`](docs/guide-outputs.html)
  - オンライン監視・チュートリアル・トラブルシューティング：[`docs/guide-online.html`](docs/guide-online.html)
- C++17 API リファレンス：[`docs/api/index.html`](docs/api/index.html)（4 層 API の詳細仕様）

## ライセンス

[MIT License](LICENSE)
