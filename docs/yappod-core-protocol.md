# `yappod_front`と`yappod_core`の内部HTTP通信

`yappod_core`は索引を開き、検索、RAG向け取得、文書更新を実行します。`yappod_front`は外部からHTTPリクエストを受け、
内容を`yappod_core`へ送って処理結果を受け取ります。

frontとcoreの間ではHTTP/1.1を使用します。検索とRAG向け取得は、本文を持つ安全で冪等な検索を表す
[RFC 10008の`QUERY`メソッド](https://www.rfc-editor.org/rfc/rfc10008.html)で送ります。文書更新は状態を変更するため
`POST`、準備完了確認は`GET`です。

このHTTP通信は同一システム内のfront/core間通信を目的としています。coreはTLS、一般利用者向け認証、CORSを備えた
公開APIではありません。通常のクライアントは[`yappod_front` HTTP API](yappod-front-api.md)を利用し、
coreのポートは内部ネットワークだけから接続できるようにしてください。

## 実装

`yappod_front`はfrontからcoreへのHTTP/1.1クライアントとしてlibcurlを使用します。検索と取得では
`CURLOPT_CUSTOMREQUEST`に`QUERY`を指定し、HTTPの版を1.1へ固定します。libcurlは既存のビルド依存関係であり、
利用者がTOMLで有効化したり接続先ライブラリを選択したりする機能ではありません。

`yappod_core`は境界付きの内部HTTP parserで要求行とヘッダーを検証します。frontの各I/O workerは
専用のlibcurlハンドルを持ち、1本のTCP接続で要求を順番に処理します。一つの接続で同時に実行する要求は
1件であり、HTTP pipeliningは行いません。HTTP/2、HTTP/3、chunked transfer codingには対応しません。

## 接続先と経路

coreの待ち受け先は`[daemon].core_host`と`core_port`です。frontは同じ値を接続先として使用します。

| 処理 | メソッド | パス | 要求本文 |
|---|---|---|---|
| 検索 | `QUERY` | `/v2/search` | UTF-8 JSON |
| RAG向け取得 | `QUERY` | `/v2/retrieve` | UTF-8 JSON |
| 文書更新 | `POST` | `/v2/documents:batch` | UTF-8 JSON |
| 準備完了確認 | `GET` | `/health/ready` | なし |

`/v2/passages:prepare`、`/health/live`、`/metrics`、`/console/`配下のパスはcoreへ転送しません。
管理画面の`/console/state.json`は、frontが既存の内部`GET /health/ready`で取得した検索用の世代と統計を使います。

既知のパスへ異なるメソッドを送ると、coreは`405 Method Not Allowed`と`Allow`を返します。検索と取得には
`Allow: QUERY`、更新には`Allow: POST`、準備完了確認には`Allow: GET`を返します。不明なパスは404です。

## 要求

検索、取得、更新では次のヘッダーが必要です。

```http
Content-Type: application/json
Accept: application/json
Content-Length: <JSONの正確なバイト数>
Connection: keep-alive
```

`Host`もHTTP/1.1の必須ヘッダーとして検証します。`Content-Type`がない場合またはJSON以外の場合は415、
`Content-Length`がない場合、0の場合、不正な場合は400です。検索と取得の要求本文上限は1 MiBです。
文書更新は`ingest_max_body_bytes`を使い、デフォルト64 MiB、最大256 MiBです。上限超過は413となります。

要求行1行の上限は8192バイト、要求ヘッダー全体の上限は65536バイトです。重複した`Host`、`Content-Type`、
`Content-Length`、`Authorization`、`Connection`、`Transfer-Encoding`、HTTP/1.1以外の要求は受理しません。
`Connection: keep-alive`を指定した接続だけを応答後も再利用します。`Connection: close`またはヘッダー省略時は
応答後に閉じます。frontは常に`keep-alive`を明示します。

検索と取得のJSONは公開APIと同じです。front/core間通信用のJSONエンベロープは追加しません。

### 検索

```http
QUERY /v2/search HTTP/1.1
Host: 127.0.0.1:18401
Content-Type: application/json
Accept: application/json
Content-Length: 73
Connection: keep-alive

{"query":"modern search","mode":"lexical","scope":"documents","limit":10}
```

### RAG向け取得

```http
QUERY /v2/retrieve HTTP/1.1
Host: 127.0.0.1:18401
Content-Type: application/json
Accept: application/json
Content-Length: 79
Connection: keep-alive

{"query":"modern search","mode":"lexical","limit":10,"max_context_bytes":16384}
```

### 文書更新と認証

`[daemon].write_token`を設定した場合、frontは公開APIでBearer認証を検証した後、同じ
`Authorization: Bearer <token>`ヘッダーをcoreへ転送します。coreも定時間比較を使って再検証します。
検証できない場合は401です。

HTTP移行前に使用していた`YTK1`バイナリエンベロープは廃止されています。認証ヘッダーは暗号化ではないため、
coreのポートへ接続できる主体からトークンを秘匿できません。coreのネットワーク到達範囲を制限してください。

## 応答

coreは通常のHTTP/1.1状態コードとJSON本文を返します。

```http
HTTP/1.1 200 OK
Server: Yappo Search Core/2.0
Content-Type: application/json; charset=utf-8
Content-Length: 58
Cache-Control: no-store
Connection: keep-alive
Accept-Query: application/json

{"generation":7,"total":1,"results":[],"next_cursor":null}
```

検索と取得の応答には、受理できるQUERY本文のメディア型を示す`Accept-Query: application/json`を付けます。
索引は更新されるため、検索、取得、エラーを含む全応答へ`Cache-Control: no-store`を付けます。
coreから受け取る応答本文のfront側上限は16 MiBです。

入力JSONのエラーコードと本文は公開APIと共通です。coreが返した正しいHTTP状態とJSONはfrontがそのまま利用者へ
転送します。接続失敗、期限超過、不正なHTTP応答、JSON以外の応答、16 MiBを超える応答は
`503 core_unavailable`へ変換します。

## 準備完了確認

frontは公開`GET /health/ready`を処理するとき、coreへ次を送ります。

```http
GET /health/ready HTTP/1.1
Host: 127.0.0.1:18401
Accept: application/json
Connection: keep-alive
```

coreは保持中のスナップショットとディスク上の運用状態を調べます。利用可能なら200、利用できなければ503を返します。
本文にはサービス名、準備完了状態、世代、セグメント数、`segment_health`、埋め込み、
コンパクション状態が含まれます。`segment_health`は保持中スナップショットとディスク上の世代が
一致するときにdescriptorから集計し、フィールドの意味は
[監視とメトリクス](observability.md)の準備完了確認と同じです。

内部の準備完了応答には、core自身の実測値をまとめた`load`も含まれます。取得できないときは
`null`です。frontは管理画面の`core.load`にだけこの情報を載せます。`load`がないcoreでも準備完了の
判定は変わりません。

| `load`のキー | 内容 |
|---|---|
| `io_threads` | coreが接続処理に使うI/Oスレッド数です。 |
| `query`、`ingest` | 検索・取得と更新の処理枠です。使用中の件数`requests`、本文バイト数`bytes`、それぞれの上限`request_limit`、`byte_limit`を返します。 |
| `search_queue`、`writer_queue` | 検索と更新の実行キューです。処理スレッド数`workers`、待ち件数`queued`、容量`capacity`、キューへの投入を拒否した累計件数`rejected`を返します。 |

準備完了確認は検索キューを経由します。キューから取り出された後に計測するので、確認要求自身は
待ち件数に入りません。処理枠とキューは別々に取得します。更新キューの容量は
`core_writer_queue_capacity + 1`で、実行中の更新も含めた受付上限と同じです。

## 処理上限と期限

frontとcoreは、検索、取得、本文断片準備について、それぞれ`max_inflight`と
`max_inflight_bytes`の処理枠を持ちます。文書更新はこの枠を消費しません。frontとcoreは単一writerの処理中とは
別に`core_writer_queue_capacity`件まで待機させます。writerは最初の要求から最大10ミリ秒、合計10000操作までを
一つの公開世代へ集約します。同じ文書IDを含む要求どうしは順序を保つため別の世代へ分けます。いずれかの
処理枠を超えると`503 overloaded`です。さらに処理中と待機中の更新本文合計を
`core_writer_queue_bytes`で制限し、HTTPヘッダーの`Content-Length`を確認した時点で予約できなければ、本文を
確保せず拒否します。

通常のJSON本文上限は1 MiBです。`POST /v2/documents:batch`だけは
`ingest_max_body_bytes`を使い、デフォルト64 MiB、設定可能な最大値256 MiBです。
通常要求には`request_timeout_ms`、文書更新には`ingest_timeout_ms`を適用します。
デフォルトはそれぞれ5000ミリ秒と60000ミリ秒です。自動再試行は行いません。

接続再利用中にcoreが先に接続を閉じた場合、libcurlは次の要求で新しい接続を確立します。frontの各I/O
workerが一つの接続キャッシュを所有するため、定常時のfrontからcoreへの接続数は最大で概ね
`front_io_threads`本です。要求間でlibcurlハンドルを共有しないため、クライアント側の排他は不要です。

## 移行と互換性

旧`YAP2`フレームと内部HTTP/1.1の自動判別や両対応は行いません。旧frontと新core、新frontと旧coreは通信できないため、
次の順序で同時更新してください。

1. 旧frontを停止します。
2. 旧coreを停止します。
3. frontとcoreの両バイナリを更新します。
4. 新coreを起動します。
5. 新frontを起動します。
6. 公開`GET /health/ready`と代表的な`QUERY /v2/search`を確認します。

設定キーとデフォルトポートは変わりません。HTTP化は将来のロードバランサー構成を妨げない通信境界にしますが、
複数coreへの索引配布、世代同期、更新の一貫性、ロードバランサー設定はこの通信仕様の対象外です。
