# 引き継ぎメモ(2026-12-23 時点)

作業を別の場所や別のセッションで再開するための要約です。詳しい経緯は DESIGN.ja.md(§1〜§36)とコミット履歴にあります。

## 現状

- 最新: v0.3.0-beta.2(2026-11-25、プレリリース、ユニバーサルパッケージ)。正式版の最新は v0.2.0。
- 動作確認: Intel MacBook Air 2017、macOS 13 Ventura(OCLP)、FireWire 400、44.1 / 48 / 88.2 / 96 kHz。Apple Silicon は未検証(テスター募集中)。
- Issue・PR・外部からの報告: まだなし。

## 構成

アプリ → CoreAudio → `Mbox3.driver`(Audio Server プラグイン、共有メモリ) → `mbox3d`(LaunchDaemon、root) → libmbox3 → IOFireWireLib → Mbox 3 Pro(TCAT DICE)。
ブラウザのコントロールパネル(`http://127.0.0.1:47310/`)は設定を送るだけで、音は通らない。

## 未解決の課題

1. **往復遅延が純正の約4倍**: 44.1 kHz・バッファ 128 で約 1430〜1630 samples(純正は Windows 7 で 356)。差は本ドライバ自身のバッファ(DESIGN §36)。
2. **セッションごとのばらつき**: 同じ設定で 1426〜2006 samples。1 回のセッション内では揃う。原因は未特定(DESIGN §35)。
3. 未検証: バッファ 64 / 256 / 512 での beta.2 の往復遅延、長時間の使用、Apple Silicon、macOS 12 以前。
4. Pro Tools の入力モニター(録音待機トラック)はプチプチ音が出ることがある。録音ファイルは正常。ダイレクトモニターはコントロールパネルで。

測定の記録は [docs/rtl-measurements.md](rtl-measurements.md)。

## 次にやること

1. beta.2 既定値で、バッファ 64 の往復遅延を測る。
2. `scripts/tune.sh` で prefill・queue・slack を段階的に下げ、`sudo build/m3_shm_check watch` の `write margin min` / `read margin min` と聴感を確かめる。`tune.sh` で縮むのは数百 samples までで、それ以上は safety と入力の読み出し目標(`driver/proto.h`、`driver/Mbox3Driver.c`)の変更が要る。
3. ばらつきの調査: デーモン再起動の直後から数分おきに往復遅延と `watch` を取る。
4. 下げた設定が安定したら beta.3 にする。
5. Avid コミュニティへの投稿(フォーラムのアカウント承認待ち)。

## 方針

- 純正ドライバのバイナリ、ファームウェア、逆アセンブル結果はリポジトリに入れない。挙動の観察(バス上のパケットなど)は可。
- 実機での作業(ビルド、インストール、測定)は作者の Mac で行う。手順は README の「Build and install from the sources」と「Troubleshooting」。
- ライセンス: LGPL-3.0-or-later。
