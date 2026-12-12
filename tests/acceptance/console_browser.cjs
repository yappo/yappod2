// Optional browser test. See docs/development.md for the prerequisites.
const assert = require("node:assert/strict");
const {execFileSync, spawn} = require("node:child_process");
const {once} = require("node:events");
const fs = require("node:fs");
const net = require("node:net");
const os = require("node:os");
const path = require("node:path");
const {setTimeout: delay} = require("node:timers/promises");
const {chromium} = require("playwright-core");

const bin = path.resolve(process.argv[2] || "build");
const shots = process.env.YAPPOD_CONSOLE_SCREENSHOTS;
const host = "127.0.0.1";

async function reserve() {
  const socket = net.createServer();
  socket.listen(0, host);
  await once(socket, "listening");
  return socket;
}

async function start(name, config, port) {
  const child = spawn(path.join(bin, name), ["--foreground", "--config", config],
    {cwd: path.dirname(config), stdio: ["ignore", "inherit", "inherit"]});
  await once(child, "spawn");
  try {
    for (let i = 0; i < 80 && child.exitCode === null; i++) {
      try {
        const response = await fetch("http://" + host + ":" + port + "/health/ready",
          {signal: AbortSignal.timeout(1000)});
        await response.text();
        if (response.ok) return child;
      } catch {
        // The listener is not up yet.
      }
      await delay(50);
    }
    throw new Error(name + " did not become ready");
  } catch (error) {
    await stop(child);
    throw error;
  }
}

async function stop(child) {
  if (!child || child.exitCode !== null || child.signalCode !== null) return;
  const done = once(child, "exit");
  child.kill("SIGTERM");
  const timer = setTimeout(() => child.kill("SIGKILL"), 4000);
  await done;
  clearTimeout(timer);
}

function makeIndex(dir, corePort, frontPort, peerPort) {
  const config = path.join(dir, "app.toml");
  fs.writeFileSync(config, `format_version=2
[index]
directory="./index"
[tokenizer]
id="unicode_nfkc_casefold_v2"
[chunking]
max_chars=1200
overlap_chars=0
[vector]
enabled=true
model_id="${peerPort ? "test-2d" : "archive-2d"}"
dimensions=2
metric="cosine"
[metadata]
filterable_fields=["section"]
[daemon]
run_directory="./run"
core_host="127.0.0.1"
front_host="127.0.0.1"
core_port=${corePort}
front_port=${frontPort}
console_enabled=true
${peerPort ? `console_peers=[{name="資料庫",host="127.0.0.1",port=${peerPort}}]` : ""}
front_io_threads=1
core_io_threads=1
core_search_threads=1
auto_compact_enabled=false
`);
  const records = [
    ["guide", "検索エンジンの仕組み", "search engine search index", [1, 0]],
    ["terms", "語彙と転置リスト", "index index index terms", [0, 1]],
    ["rank", "検索順位を比較する", "search score search", [1, 1]],
    ["literal", "記号を含む文書", "literal <em>markup</em> text", [0.8, 0.2]]
  ].map(([id, title, body, vector]) => JSON.stringify({
    id, title, body, operation: "upsert", metadata: {section: id}, vectors: [vector]
  }));
  const input = path.join(dir, "docs.ndjson");
  fs.writeFileSync(input, records.join("\n") + "\n");
  execFileSync(path.join(bin, "yappo_makeindex"), ["build", "--config", config, "--input", input]);
  return config;
}

async function checkLayout(page, name) {
  for (const width of [1200, 800, 600, 390, 320]) {
    await page.setViewportSize({width, height: 850});
    const overflow = await page.evaluate(() =>
      document.documentElement.scrollWidth - document.documentElement.clientWidth);
    assert.equal(overflow, 0, name + " overflows at " + width);
    if (name.endsWith("-search")) {
      const clipped = await page.evaluate(() => {
        const probe = document.createElement("span");
        probe.style.cssText = "position:absolute;white-space:pre;visibility:hidden";
        document.body.append(probe);
        const controls = [...document.querySelectorAll("#form select")];
        const narrow = controls.filter(control => {
          probe.style.font = getComputedStyle(control).font;
          return [...control.options].some(option => {
            probe.textContent = option.text;
            return probe.offsetWidth + 30 > control.clientWidth;
          });
        });
        probe.remove();
        return narrow.map(control => control.id);
      });
      assert.deepEqual(clipped, [], name + " clips an option at " + width);
    }
    if (shots && (width === 1200 || width === 390)) {
      await page.screenshot({path: path.join(shots, name + "-" + width + ".png"), fullPage: true});
    }
  }
  await page.setViewportSize({width: 1200, height: 850});
}

async function exercise(page, url) {
  const errors = [];
  const actions = [];
  page.on("pageerror", error => errors.push(error));
  page.on("request", r => actions.push([r.method(), r.url()]));
  const text = selector => page.locator(selector).innerText();
  const visit = async id => {
    await page.click('nav a[href="#' + id + '"]');
    await page.waitForSelector("#" + id);
  };
  const search = async () => {
    const pending = page.waitForResponse(r => r.url() === url + "/v2/search");
    await page.click("#run");
    const response = await pending;
    assert.equal(response.status(), 200, await response.text());
    await page.waitForSelector("#run:enabled");
    assert.equal(await page.locator("#query-error").isVisible(), false);
    return response.json();
  };

  await page.goto(url + "/console/");
  await page.waitForSelector("#condition:text-is('検索可能')");
  await page.waitForSelector("#refresh:enabled");
  assert.equal(await page.locator("#servers tbody tr").count(), 4);
  await page.click("#capacity summary");
  assert.match(await text("#core-load"), /検索待ち/);
  await page.click("#capacity summary");
  await page.click('#servers button:has-text("資料庫")');
  assert.match(await text("#vectors"), /archive-2d/);
  await visit("storage");
  assert.equal(await page.locator("#storage-site").inputValue(), "資料庫");
  await page.selectOption("#storage-site", {value: ""});
  await visit("status");
  assert.match(await text("#difference"), /一致/);
  assert.match(await text("#vectors"), /test-2d/);
  assert.equal(await page.locator("#legend span").count(), 7);
  await visit("search");
  await page.fill("#query", "search index");
  const first = await search();
  assert.equal(first.results.length, 3);
  await page.click("#pin");
  await page.fill("#query", "index");
  const second = await search();
  assert.equal(second.results.length, 2);
  for (const [i, item] of second.results.entries()) {
    const row = page.locator("#hit-list tr").nth(i);
    assert.equal(await row.locator("td").first().innerText(),
      String(first.results.findIndex(r => r.id === item.id) + 1));
    assert.ok((await row.innerText()).includes(item.id));
    assert.ok((await row.innerText()).includes(item.lexical_score.toFixed(6)));
  }
  assert.equal(await page.locator("#missing-list li").count(), 1);
  assert.match(await text("#compare-note"), /同じ世代/);
  await page.click("#conditions summary");
  const sent = await page.locator("#requests pre").allTextContents();
  assert.deepEqual(sent.map(body => JSON.parse(body).query), ["index", "search index"]);
  await page.click("#conditions summary");
  await page.mouse.move(0, 0);
  await checkLayout(page, "print-search");
  await page.selectOption("#style", "terminal");
  assert.match(await text("#base-label"), /search index/);
  await checkLayout(page, "terminal-search");

  await page.selectOption("#scope", "passages");
  await page.fill("#query", "literal");
  await search();
  assert.match(await text("#compare-note"), /対象が異なる/);
  await page.click("#hit-list summary");
  assert.match(await text("#hit-list"), /<em>markup<\/em>/);
  assert.equal(await page.locator("#hit-list em").count(), 0);
  await page.click("#unpin");
  await page.selectOption("#mode", "vector");
  await page.fill("#vector", "bad input");
  await page.click("#run");
  await page.waitForSelector("#query-error");
  await page.fill("#vector", "[1,0]");
  await page.click("#form summary");
  await page.fill("#filter", '{"eq":{"field":"section","value":"guide"}}');
  const filtered = await search();
  assert.equal(filtered.results.length, 1);
  assert.equal(filtered.results[0].document_id, "guide");
  assert.deepEqual(JSON.parse(await page.locator("#requests pre").textContent()).vector, [1, 0]);
  await page.selectOption("#mode", "hybrid");
  await page.fill("#query", "search");
  await search();
  await page.selectOption("#mode", "lexical");
  await page.fill("#filter", "");
  await page.fill("#query", "zzznotfound");
  assert.equal((await search()).results.length, 0);
  assert.equal(await page.locator("#hits").isVisible(), false);
  await visit("status");
  await page.click("#refresh");
  await page.waitForSelector("#refresh:enabled");
  assert.equal(await text("#traffic tr:first-child td:first-of-type"), "6");
  await checkLayout(page, "terminal-status");
  await visit("storage");
  assert.equal(await page.locator("#files tr").count(), 7);
  await checkLayout(page, "terminal-storage");
  await page.selectOption("#style", "print");
  await checkLayout(page, "print-storage");
  await visit("status");
  await checkLayout(page, "print-status");
  assert.equal(actions.filter(([method]) => method === "POST").length, 6);
  assert.ok(actions.every(([method, target]) => method === "POST" ?
    target === url + "/v2/search" : target.startsWith(url + "/console/")));
  assert.equal(actions.filter(([, target]) => target.endsWith("/state.json")).length, 2);
  assert.equal(actions.filter(([, target]) => target.endsWith("/peers.json")).length, 2);
  await page.selectOption("#style", "terminal");
  await page.reload();
  await page.waitForSelector("#condition:text-is('検索可能')");
  await page.waitForSelector("#refresh:enabled");
  assert.equal(await page.locator("#style").inputValue(), "terminal");
  await visit("search");
  assert.equal(await page.locator("#query").inputValue(), "");
  assert.equal(await page.locator("#current").isVisible(), false);
  await visit("status");
  assert.deepEqual(errors, []);
}

async function startPair(dir, peerPort) {
  fs.mkdirSync(dir);
  const a = await reserve();
  let b, config, frontPort;
  const corePort = a.address().port;
  try {
    b = await reserve();
    frontPort = b.address().port;
    config = makeIndex(dir, corePort, frontPort, peerPort);
  } finally {
    a.close();
    b?.close();
  }
  const core = await start("yappod_core", config, corePort);
  try {
    const front = await start("yappod_front", config, frontPort);
    return {front, core, frontPort};
  } catch (error) {
    await stop(core);
    throw error;
  }
}

async function checkSlowPeer(local, peer) {
  // Hold the former peer's port open without replying. Local front has only one I/O thread.
  const server = net.createServer();
  const url = "http://" + host + ":" + local.frontPort;
  server.listen(peer.frontPort, host);
  await once(server, "listening");
  let socket;
  try {
    const received = once(server, "connection", {signal: AbortSignal.timeout(5000)});
    const pending = fetch(url + "/console/peers.json");
    [socket] = await received;
    const response = await fetch(url + "/v2/search", {
      method: "POST", headers: {"content-type": "application/json"},
      body: JSON.stringify({mode: "lexical", query: "search"}),
      signal: AbortSignal.timeout(2000)
    });
    assert.equal(response.status, 200);
    assert.equal((await response.json()).results.length, 2);
    const states = await (await pending).json();
    assert.equal(states[0].error, "timeout");
  } finally {
    socket?.destroy();
    server.close();
  }
}

async function main() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "yappod2-console-"));
  let local, peer, browser;
  try {
    peer = await startPair(path.join(dir, "archive"));
    local = await startPair(path.join(dir, "local"), peer.frontPort);
    const {front, core, frontPort} = local;
    browser = await chromium.launch({
      executablePath: process.env.YAPPOD_CHROMIUM,
      headless: true, args: ["--disable-gpu", "--disable-software-rasterizer", "--renderer-process-limit=1"]
    });
    const page = await browser.newPage({locale: "ja-JP"});
    page.setDefaultTimeout(5000);
    await exercise(page, "http://" + host + ":" + frontPort);
    await stop(peer.core);
    assert.equal(peer.core.exitCode, 0);
    await page.click("#refresh");
    await page.waitForSelector("#refresh:enabled");
    assert.equal(await page.locator("#condition").innerText(), "検索可能");
    await page.click('#servers button:has-text("資料庫")');
    assert.equal(await page.locator("#condition").innerText(), "準備未完了");
    assert.match(await page.locator("#servers").innerText(), /応答なし/);
    assert.match(await page.locator("#legend").innerText(), /転置リスト/);
    if (shots) await page.screenshot({path: path.join(shots, "terminal-degraded.png"), fullPage: true});
    await stop(peer.front);
    assert.equal(peer.front.exitCode, 0);
    await page.click("#refresh");
    await page.waitForSelector("#refresh:enabled");
    assert.match(await page.locator("#servers").innerText(), /接続できません/);
    assert.equal(await page.locator("#condition").innerText(), "検索可能");
    await checkSlowPeer(local, peer);
    await stop(core);
    assert.equal(core.exitCode, 0);
    await page.click("#refresh");
    await page.waitForSelector("#condition:text-is('準備未完了')");
    assert.match(await page.locator("#generations").innerText(), /未取得/);
    assert.ok(await page.locator("#warning").isVisible());
    const disk = await page.locator("#legend").innerText();
    assert.match(disk, /転置リスト/);
    await stop(front);
    assert.equal(front.exitCode, 0);
    await page.click("#refresh");
    await page.waitForSelector('#warning:has-text("表示中の値")');
    assert.equal(await page.locator("#legend").innerText(), disk);
    console.log("Console browser checks passed");
  } finally {
    if (browser) await browser.close();
    for (const pair of [local, peer]) {
      await stop(pair?.front);
      await stop(pair?.core);
    }
    fs.rmSync(dir, {recursive: true, force: true});
  }
}

main().catch(error => { console.error(error); process.exitCode = 1; });
