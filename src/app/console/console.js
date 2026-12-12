const byId = id => document.getElementById(id);
const number = value => Number.isSafeInteger(value) && value >= 0
  ? value.toLocaleString("ja-JP") : "未取得";
const bytes = value => Number.isSafeInteger(value) ? number(value) + " B" : "未取得";
const generation = value => value > 0 ? number(value) : "未取得";
const date = new Intl.DateTimeFormat("ja-JP", {
  month: "numeric", day: "numeric", hour: "2-digit", minute: "2-digit", second: "2-digit"
});

function element(tag, text, className) {
  const node = document.createElement(tag);
  if (text !== undefined) node.textContent = text;
  if (className) node.className = className;
  return node;
}

function facts(id, entries) {
  byId(id).replaceChildren(...entries.map(([label, value]) => {
    const row = element("div");
    row.append(element("dt", label), element("dd", value));
    return row;
  }));
}

function selectPage() {
  const page = ["#search", "#storage"].includes(location.hash) ? location.hash : "#status";
  for (const link of document.querySelectorAll("nav a")) {
    const selected = link.hash === page;
    byId(link.hash.slice(1)).hidden = !selected;
    if (selected) {
      link.setAttribute("aria-current", "page");
      document.title = link.textContent + " — yappod2";
    } else {
      link.removeAttribute("aria-current");
    }
  }
  if (sites.length) showWarning();
  window.scrollTo(0, 0);
}

function selectStyle(value) {
  const style = value === "terminal" ? "terminal" : "print";
  document.documentElement.dataset.style = style;
  byId("style").value = style;
}

const components = {
  documents: "文書・本文断片", positions: "出現位置", postings: "転置リスト",
  terms: "語彙", metadata: "メタデータ", vectors: "ベクトル",
  tombstones: "削除標識", ann: "近似最近傍索引"
};

function renderStorage(data, disk) {
  const health = data.segment_health;
  const total = disk ? health.component_file_bytes : null;
  const files = Object.entries(data.component_bytes).sort((a, b) => b[1] - a[1]);
  const portions = element("div", undefined, "portions");
  portions.setAttribute("aria-hidden", "true");
  byId("files").replaceChildren();
  byId("legend").replaceChildren();
  for (const [key, size] of files) {
    const label = components[key] || key;
    const share = total > 0 ? size * 100 / total : 0;
    const ratio = share < 0.01 && size > 0 ? "<0.01%" : share.toFixed(2) + "%";
    const mark = element("i", undefined, "part-" + key);
    mark.setAttribute("aria-hidden", "true");
    const segment = mark.cloneNode();
    segment.style.width = share + "%";
    portions.append(segment);
    const item = element("span");
    item.append(mark.cloneNode(), label, element("b", ratio));
    byId("legend").append(item);
    const row = element("tr");
    const heading = element("th");
    heading.scope = "row";
    heading.append(mark, label, element("small", key));
    row.append(heading, element("td", number(size)), element("td", ratio));
    byId("files").append(row);
  }
  for (const volume of document.querySelectorAll(".volume")) {
    const count = element("div", number(total));
    if (Number.isSafeInteger(total)) count.append(element("span", "B"));
    volume.replaceChildren(count, portions.cloneNode(true));
  }
  byId("disk-generation").textContent = "ディスクの世代　" + generation(data.generation);
  facts("segments", [
    ["セグメント数", number(disk && data.segments)],
    ["最小サイズ", bytes(disk && health.smallest_segment_bytes)],
    ["最大サイズ", bytes(disk && health.largest_segment_bytes)],
    ["小セグメントの最大連続数", number(disk && health.small_segment_run)]
  ]);
  facts("compaction", [
    ["設定", !disk ? "未取得" : health.auto_compaction_enabled ? "有効" : "無効"],
    ["小セグメントの境界", bytes(disk && health.small_segment_threshold_bytes)],
    ["実行を検討する連続数", number(disk && health.auto_compaction_trigger_segments)],
    ["統合の判定", !disk ? "未取得" : health.auto_compaction_needed ? "必要" : "不要"]
  ]);
}

function renderTraffic(traffic) {
  const names = {search: "検索", retrieve: "取得・分割", ingest: "更新"};
  byId("traffic").replaceChildren();
  for (const [key, label] of Object.entries(names)) {
    const item = traffic[key];
    const counts = [item["2xx"], item["4xx"], item["5xx"]];
    const total = counts.reduce((sum, value) => sum + value, 0);
    const mean = total > 0 ? (item.elapsed_us / total / 1000).toFixed(2) + " ms" : "—";
    const row = element("tr");
    const heading = element("th", label);
    heading.scope = "row";
    row.append(heading, ...counts.map(n => element("td", number(n))), element("td", mean));
    byId("traffic").append(row);
  }
}

function renderStatus(data) {
  const disk = data.generation > 0;
  const core = data.search_generation;
  const known = disk && data.core.ready && Number.isSafeInteger(core) && Number.isSafeInteger(data.generation);
  const health = data.segment_health;
  const pipeline = data.update_pipeline;
  const ann = data.ann;
  const vector = disk && data.embedding.state !== "disabled";
  const states = {idle: "待機中", running: "実行中", succeeded: "成功", failed: "失敗", interrupted: "中断"};
  byId("condition").textContent = data.ready ? "検索可能" : "準備未完了";
  byId("readiness").classList.toggle("attention", !known || core !== data.generation);
  facts("generations", [
    ["ディスクの世代", generation(data.generation)],
    ["検索中の世代", generation(core)]
  ]);
  byId("difference").textContent = !known ? "世代を照合できません。" :
    core === data.generation ? "両方の世代が一致しています。" :
    core < data.generation ? "検索中の索引は " + number(data.generation - core) + " 世代前です。" :
    "検索中の世代が新しいため、状態を再取得してください。";
  facts("records", [
    ["セグメント", number(disk && data.segments)],
    ["文書", number(disk && health.document_records)],
    ["本文断片", number(disk && health.passage_records)],
    ["削除標識", number(disk && health.tombstone_records)]
  ]);
  facts("updates", [
    ["更新した操作数", number(data.core.ready && pipeline.operations)],
    ["公開した世代数", number(data.core.ready && pipeline.published_generations)],
    ["保守開始の延期回数", number(data.core.ready && pipeline.maintenance_foreground_deferrals)],
    ["コンパクション", states[data.compaction.state] || "不明"],
    ["更新ログからの回復回数", number(data.core.ready && pipeline.wal_recoveries)]
  ]);
  facts("vectors", !vector ? [["設定", disk ? "無効" : "未取得"]] : [
    ["モデル", data.embedding.model_id],
    ["次元", number(data.embedding.dimensions)],
    ["基底の世代", generation(data.core.ready && ann.base_generation)],
    ["差分セグメント", number(data.core.ready && ann.delta_segments)],
    ["再構築の失敗回数", number(data.core.ready && ann.rebuild_failures)]
  ]);
  renderTraffic(data.traffic);
  renderStorage(data, disk);
}

const address = ({host, port}) => (host.includes(":") && !host.startsWith("[") ? "[" + host + "]" : host) + ":" + port;
const usage = (used, limit) => number(used) + " / " + number(limit);
const peerErrors = {
  timeout: "応答時間を超過", not_found: "管理画面なし（404）",
  unreachable: "接続できません", invalid_response: "応答形式を確認できません"
};
let sites = [];
let selectedName = "";
let lastRead = null;
let refreshFailure = "";

function loadDetails(id, load) {
  if (!load) {
    facts(id, [["処理状況", "未取得"]]);
    return;
  }
  const entries = [["I/O スレッド数", number(load.io_threads)]];
  for (const [label, limit, queue] of [
    ["検索", load.query, load.search_queue], ["更新", load.ingest, load.writer_queue]
  ]) {
    entries.push([label + "枠", usage(limit.requests, limit.request_limit)],
      [label + "の本文量（B）", usage(limit.bytes, limit.byte_limit)]);
    if (queue) {
      entries.push([label + "の処理スレッド数", number(queue.workers)],
        [label + "待ち", usage(queue.queued, queue.capacity)],
        [label + "の受付拒否", number(queue.rejected)]);
    }
  }
  facts(id, entries);
}

function serverRow(group, site, role) {
  const data = site.state;
  const core = role === "core";
  const row = group.insertRow();
  if (!core && sites.length > 1) {
    const heading = element("th", undefined, "site");
    heading.scope = "rowgroup";
    heading.rowSpan = data ? 2 : 1;
    if (data) {
      const button = element("button", site.name || "接続先");
      button.type = "button";
      button.addEventListener("click", () => selectSite(site.name));
      heading.append(button);
    } else {
      heading.textContent = site.name;
    }
    row.append(heading);
  }
  const identity = element("th", role, "identity");
  identity.scope = "row";
  identity.append(element("small", core ? address(data.core) : site.address));
  row.append(identity);
  if (!data) {
    const failure = element("td", peerErrors[site.error] || "未取得", "fault");
    failure.colSpan = 6;
    row.append(failure);
    return;
  }
  const load = core ? data.core.load : data.front;
  const status = core ? (data.core.ready ? "検索可能" :
    data.core.http_status ? "準備未完了" : "応答なし") :
    (data.generation ? "応答あり" : "索引未取得");
  const healthy = core ? data.core.ready : data.generation > 0;
  const condition = element("td", status, healthy ? "healthy" : "fault");
  if (core && data.core.http_status) condition.append(element("small", "HTTP " + data.core.http_status));
  row.append(condition);
  const slot = item => item ? usage(item.requests, item.request_limit) : "未取得";
  const waiting = queue => !core ? "—" : queue ? usage(queue.queued, queue.capacity) : "未取得";
  const values = [generation(core ? data.search_generation : data.generation), slot(load?.query),
    slot(load?.ingest), waiting(load?.search_queue), waiting(load?.writer_queue)];
  values.forEach((value, i) => {
    const cell = element("td", value);
    if (i === 0 && core && data.generation && data.search_generation &&
        data.generation !== data.search_generation) {
      cell.className = "fault";
      cell.append(element("small", "世代差あり"));
    }
    cell.dataset.label = byId("servers").tHead.rows[0].cells[i + 3].textContent;
    row.append(cell);
  });
}

function currentSite() {
  return sites.find(item => item.name === selectedName && item.state) || sites[0];
}

function showWarning() {
  const site = location.hash === "#search" ? sites[0] : currentSite();
  const warning = byId("warning");
  warning.textContent = refreshFailure || (!site || site.state.ready ? "" :
    (site.name || site.address) + " は検索の準備が完了していません。取得できない項目は未取得と表示します。");
  warning.hidden = !warning.textContent;
}

function selectSite(name) {
  selectedName = name;
  const site = currentSite();
  selectedName = site.name;
  for (const group of byId("servers").tBodies) {
    const button = group.querySelector("button");
    if (button) button.setAttribute("aria-pressed", String(group.dataset.name === selectedName));
  }
  byId("storage-site").value = selectedName;
  byId("selected-site").textContent = (site.name || "接続先") + "　" + site.address;
  showWarning();
  loadDetails("front-load", site.state.front);
  loadDetails("core-load", site.state.core.load);
  renderStatus(site.state);
}

function renderServers(local, peers, message) {
  sites = [{name: "", address: location.host, state: local}, ...peers];
  const table = byId("servers");
  const picker = byId("storage-site");
  for (const group of Array.from(table.tBodies)) group.remove();
  byId("site-label").hidden = sites.length === 1;
  picker.replaceChildren();
  picker.hidden = sites.length === 1;
  for (const site of sites) {
    const group = table.createTBody();
    group.dataset.name = site.name;
    serverRow(group, site, "front");
    if (site.state) {
      serverRow(group, site, "core");
      picker.add(new Option(site.name || location.host, site.name));
    }
  }
  if (selectedName && !currentSite().name) {
    message = (message || selectedName + " を取得できません。") + " 接続先の情報を表示します。";
  }
  byId("server-note").textContent = message || "処理中・待機中の件数 ／ 上限";
  selectSite(selectedName);
}

function isSnapshot(data) {
  return data?.service === "yappod_front" && typeof data.ready === "boolean" &&
    data.front?.query && data.front.ingest && typeof data.core?.host === "string" &&
    (!data.core.load || (data.core.load.query && data.core.load.ingest)) &&
    data.traffic?.search && data.traffic.retrieve && data.traffic.ingest && data.component_bytes &&
    data.segment_health && data.ann && data.update_pipeline && data.compaction && data.embedding;
}

async function readPeers(local) {
  const response = await fetch("peers.json", {cache: "no-store"});
  if (!response.ok) throw new Error("HTTP " + response.status);
  const peers = await response.json();
  if (!Array.isArray(peers) || peers.length !== local.peer_count) throw new Error("登録先が変わりました");
  return peers.map(peer => ({
    name: peer.name, address: address(peer), error: peer.error || "invalid_response",
    state: isSnapshot(peer.state) ? peer.state : null
  }));
}

async function refresh() {
  const button = byId("refresh");
  button.disabled = true;
  button.textContent = "取得中…";
  try {
    const response = await fetch("state.json", {cache: "no-store"});
    if (!response.ok && response.status !== 503) throw new Error("HTTP " + response.status);
    const data = await response.json();
    if (!isSnapshot(data)) throw new Error("応答の形式が異なります");
    const embedding = data.embedding;
    byId("vector-hint").textContent = !data.generation ? "" : embedding.state === "disabled" ?
      "この索引ではベクトル検索が無効です。" :
      embedding.model_id + "　" + number(embedding.dimensions) + " 次元";
    byId("search-host").hidden = !data.peer_count;
    byId("search-host").textContent = "検索先　" + location.host;
    refreshFailure = "";
    lastRead = date.format(new Date());
    byId("observed").textContent = lastRead + " 取得";
    if (data.peer_count) {
      if (!sites.length) renderServers(data, [], "ほかのサーバーを取得中…");
      let peers;
      try {
        peers = await readPeers(data);
      } catch (error) {
        renderServers(data, [], "ほかのサーバーを取得できません（" + error.message + "）");
        return;
      }
      renderServers(data, peers);
    } else {
      renderServers(data, []);
    }
  } catch (error) {
    refreshFailure = "状態の取得に失敗しました（" + error.message + "）。" +
      (lastRead ? "表示中の値は " + lastRead + " の記録です。" : "");
    showWarning();
    if (!lastRead) {
      byId("observed").textContent = "未取得";
      byId("condition").textContent = "状態不明";
    }
  } finally {
    button.textContent = "状態を更新";
    button.disabled = false;
  }
}

byId("storage-site").addEventListener("change", event => selectSite(event.target.value));

const modeNames = {lexical: "語彙", vector: "ベクトル", hybrid: "語彙とベクトル"};
const operators = {or: "OR", and: "AND", phrase: "フレーズ"};
let result = null;
let baseline = null;

function syncMode() {
  const mode = byId("mode").value;
  const lexical = mode !== "vector";
  const vector = mode !== "lexical";
  byId("query").required = lexical;
  byId("query").parentElement.hidden = !lexical;
  byId("operator").parentElement.hidden = !lexical;
  byId("vector").required = vector;
  byId("vector").parentElement.hidden = !vector;
}

function parseField(id, label) {
  try {
    return JSON.parse(byId(id).value);
  } catch {
    throw new Error(label + "の JSON が不正です。");
  }
}

function searchRequest() {
  const mode = byId("mode").value;
  const request = {mode, scope: byId("scope").value, limit: byId("limit").valueAsNumber};
  if (mode !== "vector") {
    request.query = byId("query").value.trim();
    if (!request.query) throw new Error("検索語を入力してください。");
    const op = byId("operator").value;
    if (op === "phrase") request.phrase = true;
    else request.operator = op;
  }
  if (mode !== "lexical") {
    const vector = parseField("vector", "ベクトル");
    if (!Array.isArray(vector) || !vector.length || !vector.every(Number.isFinite))
      throw new Error("ベクトルは数値の配列で指定してください。");
    request.vector = vector;
  }
  if (byId("filter").value.trim()) {
    const filter = parseField("filter", "フィルター");
    if (!filter || typeof filter !== "object" || Array.isArray(filter))
      throw new Error("フィルターはオブジェクトで指定してください。");
    request.filter = filter;
  }
  return request;
}

function describe(run) {
  const r = run.request;
  const words = [r.scope === "documents" ? "文書" : "本文断片", modeNames[r.mode]];
  if (r.query) words.push(operators[r.phrase ? "phrase" : r.operator]);
  if (r.filter) words.push("絞り込みあり");
  words.push("上限 " + r.limit + " 件", "世代 " + generation(run.generation));
  return words.join(" ／ ");
}

function requestBlock(label, run) {
  const block = element("div");
  block.append(element("strong", label), element("pre", JSON.stringify(run.request)));
  return block;
}

function hitRow(hit, rank, previous, compare) {
  const row = element("tr");
  const changed = previous && previous.rank !== rank;
  const before = element("td", previous ? previous.rank : "圏外");
  before.hidden = !compare;
  const position = element("th");
  position.scope = "row";
  position.append(element("span", rank, !before.hidden && (!previous || changed) ? "changed" : ""));
  const detail = element("details");
  const title = element("summary", hit.title || hit.id);
  detail.append(title, element("p", hit.snippet || "抜粋なし"));
  if (hit.id !== hit.document_id) detail.append(element("p", "親文書　" + hit.document_id));
  if (hit.url) detail.append(element("p", hit.url));
  const content = element("td");
  content.append(detail);
  if (hit.title) content.append(element("small", hit.id));
  const scores = element("td");
  const score = value => Number.isFinite(value) ? value.toFixed(6) : "—";
  const lines = [["語彙", "lexical_score"], ["ベクトル", "vector_score"], ["統合", "fused_score"]];
  for (const [label, field] of lines) {
    const line = element("div", undefined, "score");
    line.append(element("span", label), score(hit[field]));
    if (compare) {
      const original = element("small", previous ? score(previous.item[field]) : "—");
      original.prepend(element("b", "元 "));
      line.append(original);
    }
    scores.append(line);
  }
  row.append(position, before, content, scores);
  return row;
}

function renderResults() {
  const r = result.request;
  const sameScope = baseline && baseline.request.scope === r.scope;
  const compare = !!sameScope && baseline !== result;
  const ident = run => run.request.query || "ベクトル検索";
  const hits = byId("hit-list");
  byId("comparison").hidden = !baseline;
  byId("base-label").textContent = baseline ? ident(baseline) + "　" + describe(baseline) : "";
  byId("current").hidden = false;
  byId("pin").disabled = baseline === result;
  byId("result-title").textContent = ident(result);
  byId("result-meta").textContent = describe(result);
  byId("notice").textContent = result.results.length + " 件を取得　" +
    result.ms.toFixed(1) + " ms（ブラウザで計測）";
  byId("compare-note").textContent = !baseline ? "" :
    baseline === result ? "比較元を固定しました。条件を変えて検索してください。" :
    !sameScope ? "検索対象が異なるため、順位を比較していません。" :
    baseline.generation !== result.generation ? "異なる世代の結果です。索引の更新でも順位は変わります。" :
    "同じ世代の結果です。圏外は比較元の取得範囲にないことを示します。";
  byId("base-rank").hidden = !compare;
  byId("hits").hidden = result.results.length === 0;
  byId("hits").classList.toggle("comparing", compare);
  const requests = byId("requests");
  requests.replaceChildren(requestBlock("今回", result));
  if (baseline && baseline !== result) requests.append(requestBlock("比較元", baseline));
  byId("item-label").textContent = r.scope === "documents" ? "文書" : "本文断片";
  const other = new Map();
  if (compare) baseline.results.forEach((item, i) => other.set(item.id, {rank: i + 1, item}));
  hits.replaceChildren();
  result.results.forEach((item, i) => {
    hits.append(hitRow(item, i + 1, other.get(item.id), compare));
    other.delete(item.id);
  });
  byId("missing").hidden = !other.size;
  byId("missing").open = false;
  byId("missing-title").textContent = "比較元だけにある結果　" + other.size + " 件";
  byId("missing-list").replaceChildren(...Array.from(other.values(), ({rank, item}) => {
    const li = element("li", (item.title ? item.title + "　" : "") + item.id);
    li.value = rank;
    return li;
  }));
}

async function search(event) {
  event.preventDefault();
  const button = byId("run");
  if (button.disabled) return;
  const errorBox = byId("query-error");
  errorBox.hidden = true;
  button.disabled = true;
  button.textContent = "検索中…";
  try {
    const request = searchRequest();
    const start = performance.now();
    const response = await fetch("../v2/search", {
      method: "POST", headers: {"Content-Type": "application/json"}, body: JSON.stringify(request)
    });
    const data = await response.json();
    if (!response.ok) throw new Error("HTTP " + response.status + "　" +
      (data.error?.code || "") + " " + (data.error?.message || ""));
    if (!Array.isArray(data.results) || !Number.isSafeInteger(data.generation))
      throw new Error("検索応答の形式を確認できません。");
    result = {request, generation: data.generation, results: data.results, ms: performance.now() - start};
    renderResults();
  } catch (error) {
    errorBox.textContent = error.message + (result ? " 表示中の結果は前回のものです。" : "");
    errorBox.hidden = false;
  } finally {
    button.disabled = false;
    button.textContent = "検索する";
  }
}

byId("host").textContent = location.host;
try {
  selectStyle(localStorage.getItem("yappod2.console.style"));
} catch {
  selectStyle("print");
}
byId("style").addEventListener("change", event => {
  selectStyle(event.target.value);
  try {
    localStorage.setItem("yappod2.console.style", event.target.value);
  } catch {
    // The selected style still applies to this page if storage is unavailable.
  }
});
window.addEventListener("hashchange", selectPage);
byId("refresh").addEventListener("click", refresh);
byId("mode").addEventListener("change", syncMode);
byId("form").addEventListener("submit", search);
byId("pin").addEventListener("click", () => {
  baseline = result;
  renderResults();
});
byId("unpin").addEventListener("click", () => {
  baseline = null;
  renderResults();
});
selectPage();
syncMode();
refresh();
