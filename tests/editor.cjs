const { chromium } = require("playwright"),
  fs = require("fs"),
  assert = require("node:assert/strict");
(async () => {
  const browser = await chromium.launch({ headless: true });
  try {
    const errors = [],
      page = await browser.newPage({ viewport: { width: 1380, height: 940 } });
    page.on("pageerror", (e) => errors.push(e.message));
    const data = JSON.parse(fs.readFileSync("examples/corsa/project.json", "utf8"));
    const bus = { ready: true, listen: true, rx: 231, tx: 0, errors: 0, rate: 500000 };
    let state = {
      revision: 14,
      active: 0,
      previous: 2,
      draft: 1,
      running: true,
      fault: "",
      lua_bytes: 15500,
      uptime: 245,
      buses: [bus, { ...bus, rate: 33333 }],
      external: false,
      policy: 0,
      retries: 2,
      delay: 3,
      ssid: "Workshop",
      elm: {
        enabled: false,
        mode: "virtual",
        wifi: true,
        ble: true,
        version: 3,
        base: 0x600,
        bus: 0,
        ttl: 250,
        commands: 0,
      },
    };
    const saved = [];
    let logEpoch = 5, history = ["ATAT1\r", "ATAL\r", "<img src=x>\r"].map((rx, i) => ({
      seq: i + 1, session: i < 2 ? 1 : 2, atUs: 135500 + i * 12000, elapsedUs: 680 + i * 20,
      transport: i < 2 ? "BLE" : "TCP", waitMs: 200, adaptive: 1, allowLong: i === 1,
      rxHex: Buffer.from(rx).toString("hex"), rxBytes: rx.length, tx: i < 2 ? "OK\r\r>" : "?\r\r>", sent: true
    }));
    await page.route("**/*", (r) => {
      const url = new URL(r.request().url()),
        action = url.pathname.split("/").pop();
      if (url.host !== "gateway.test") return r.abort();
      if (url.pathname === "/")
        return r.fulfill({
          contentType: "text/html; charset=utf-8",
          body: fs.readFileSync("web/index.html"),
        });
      if (action === "elm-log") {
        const b = r.request().postDataJSON();
        if (b.clear) { history = []; logEpoch++; }
        const start = b.epoch === logEpoch ? b.cursor : 0;
        const rows = history.slice(start, start + 2);
        return r.fulfill({ json: { epoch: logEpoch, cursor: start + rows.length, head: history.length, lost: 0, rows } });
      }
      if (action === "elm") {
        Object.assign(state.elm, r.request().postDataJSON(), { remaining: 3600 });
        return r.fulfill({ json: state.elm });
      }
      if (action === "elm-sensors")
        return r.fulfill({ json: fs.readFileSync("examples/car-scanner/emu-black.csv", "utf8") });
      if (action === "save") {
        saved.push(r.request().postDataJSON().files);
        state.revision++;
      }
      return r.fulfill({
        json:
          {
            status: state,
            setup: { setup_required: true },
            login: { token: "fixture" },
            project: { ...state, files: data },
            firmware: {
              phase: "idle",
              running: { build: "CAB0FD99B549", version: "H784.1-2.1.0" },
              previous: { version: "H784.1-2.0.0", build: "4F0149706B" },
              last_result: "installed",
            },
            save: state,
          }[action] || true,
      });
    });
    await page.addInitScript(() => {
      window.WebSocket = class {
        constructor(url) {
          this.url = url;
          setTimeout(() => this.onopen(), 10);
        }
        close() {}
        send(message) {
          if (!this.url.endsWith("/capture")) return;
          const { token, bus } = JSON.parse(message);
          if (token !== "fixture" || bus !== -1) throw Error("wrong subscription");
          const data = new ArrayBuffer(112),
            v = new DataView(data);
          v.setUint32(0, 0x54324331);
          v.setUint16(4, 64, true);
          v.setUint16(6, 2, true);
          v.setBigUint64(16, 3n, true);
          v.setBigUint64(64, 123456n, true);
          v.setUint32(72, 0x123456, true);
          v.setUint16(76, 2, true);
          v.setUint8(78, 3);
          v.setUint8(79, 3);
          new Uint8Array(data, 80, 3).set([1, 170, 254]);
          v.setUint8(103, 32);
          this.onmessage({ data });
        }
      };
    });
    await page.goto("https://gateway.test/");
    await page.waitForSelector("#again:visible", { timeout: 3000 });
    const screen = async (label) => {
      if (!process.env.SCREENSHOTS) return;
      fs.mkdirSync("logs", { recursive: true });
      await page.screenshot({ path: "logs/" + label + ".png", fullPage: true });
    };
    await screen("theme-login");
    await page.fill("#pw", "fixturepassword");
    await page.fill("#again", "fixturepassword");
    await page.click("#accountSubmit");
    await page.waitForSelector("#confirmRow", { state: "hidden", timeout: 2500 });
    await page.fill("#pw", "fixturepassword");
    await page.click("#accountSubmit");
    await page.waitForSelector("#source.painted", { timeout: 2500 });
    await screen("theme-editor");
    for (const [w, h] of [
      [1380, 940],
      [1024, 760],
      [821, 960],
      [768, 980],
      [390, 844],
      [320, 760],
    ]) {
      await page.setViewportSize({ width: w, height: h });
      for (const name of ["settings", "monitor", "project"]) {
        await page.click("[data-tab=" + name + "]");
        if ((w === 390 || w === 1380) && (name !== "project" || w === 390)) await screen("theme-" + name + w);
        const bad = await page.evaluate(() =>
          [...document.querySelectorAll("body,.box,nav,.bar,.workspace,fieldset")]
            .filter((e) => e.scrollWidth - e.clientWidth > 2)
            .map((e) => [e.id || e.className || e.tagName, e.scrollWidth, e.clientWidth]),
        );
        assert.deepEqual(bad, [], name + " overflows at " + w + "px");
      }
    }
    await page.setViewportSize({ width: 1380, height: 940 });
    await page.click("[data-tab=settings]");
    await page.waitForFunction(() => document.querySelectorAll(".exchange").length === 3);
    assert.equal(await page.locator("#elmRows img").count(), 0);
    assert.match(await page.textContent("#elmRows"), /ATAL\\r/);
    await page.click("#elmPause");
    assert.equal(await page.textContent("#elmFeed"), "Paused");
    await page.selectOption("#elmFilter", "TCP");
    assert.equal(await page.locator(".exchange").count(), 1);
    await page.selectOption("#elmFilter", "");
    await page.check("#elmAt");
    assert.equal(await page.locator(".exchange").count(), 2);
    const [exchanges] = await Promise.all([page.waitForEvent("download"), page.click("#elmExport")]);
    const journal = JSON.parse(fs.readFileSync(await exchanges.path(), "utf8"));
    assert.deepEqual(journal.map((r) => r.rx), ["ATAT1\r", "ATAL\r"]);
    assert.equal(journal[1].tx, "OK\r\r>");
    if (process.env.SCREENSHOTS) await page.locator("#elmJournal").screenshot({ path: "logs/elm-log.png" });
    page.once("dialog", dialog => dialog.accept());
    await page.click("#elmClear");
    await page.waitForFunction(() => !document.querySelector(".exchange"));
    await page.click("#elmPause");
    await page.selectOption("#elmMode", "hybrid");
    assert.ok(await page.isDisabled("#elmPersist"));
    await page.selectOption("#elmMode", "virtual");
    await page.click("#elmStart");
    await page.waitForFunction(() => document.getElementById("elmState").textContent === "60 min left");
    assert.equal(state.elm.base, 1536);
    assert.ok(state.elm.wifi && state.elm.ble && !state.elm.allowPhysical);
    await page.click("#elmStop");
    await page.waitForFunction(() => document.getElementById("elmState").textContent === "Off");
    const [sensors] = await Promise.all([page.waitForEvent("download"), page.click("#elmCsv")]);
    assert.equal(
      fs
        .readFileSync(await sensors.path(), "utf8")
        .trim()
        .split(/\r?\n/).length,
      17,
    );
    await page.click("[data-tab=monitor]");
    await page.click("#record");
    await page.waitForFunction(() => document.getElementById("captureState").textContent === "Recording");
    await page.click("#record");
    assert.match(await page.textContent("#captureInfo"), /2 records .*3 overwritten .*1 bus gap/);
    const [download] = await Promise.all([page.waitForEvent("download"), page.click("#saveTrace")]);
    const csv = fs
      .readFileSync(await download.path(), "utf8")
      .trim()
      .split(/\r?\n/);
    assert.equal(csv[1], "123456,B,rx,0x123456,1,0,3,01AAFE,2,3");
    assert.match(csv[2], /^0,A,gap,/);
    await page.click("[data-tab=project]");
    const code = page.locator("#code");
    await code.focus();
    await page.keyboard.press("Control+End");
    await page.keyboard.type("x");
    await page.keyboard.press("Control+z");
    assert.equal(await code.inputValue(), data.main);
    await page.click(".files button:nth-child(2)");
    assert.equal(await page.textContent("#ink"), data.cluster);
    const sample = [
      '--[==[ can.send("ignore")',
      "--]]",
      "end ]==]",
      'local msg = [=[a <img src=x> & "string" ]=]',
      "local n=0x1.AFp-2 + .75e+4 -- inline",
      'if not true then can.send(CAN_A,0x600,"-- ok") end',
      "-- 🎉",
      "\t".repeat(2) + "x".repeat(450),
      ...Array(90).fill('print("msg")'),
      "",
    ].join("\n");
    await code.fill(sample);
    assert.equal(await page.textContent("#ink"), sample);
    assert.equal(await page.locator("#ink img").count(), 0);
    assert.deepEqual(await page.locator("#ink .num").allTextContents(), ["0x1.AFp-2", ".75e+4", "0x600"]);
    assert.equal(await page.locator("#ink .comment").count(), 3);
    assert.equal(await page.locator("#ink .const").count(), 2);
    assert.equal(await page.locator("#ink .api").count(), 1);
    await code.evaluate((e) => {
      e.scrollTop = 777;
      e.scrollLeft = 263;
    });
    await page.waitForFunction(
      () => new DOMMatrixReadOnly(getComputedStyle(document.getElementById("ink")).transform).m42 === -777,
    );
    assert.deepEqual(
      await page.evaluate(() =>
        ["ink", "numbers"].map((id) => {
          const style = getComputedStyle(document.getElementById(id));
          let m = new DOMMatrixReadOnly(style.transform);
          return [m.m41, m.m42];
        }),
      ),
      [
        [-263, -777],
        [0, -777],
      ],
    );
    await code.focus();
    await page.keyboard.press("Control+End");
    await page.keyboard.press("Tab");
    assert.equal(await page.textContent("#ink"), sample + "  ");
    await Promise.all([page.waitForRequest((r) => r.url().endsWith("/save")), page.click("#save")]);
    assert.equal(saved[0].cluster, sample + "  ");
    assert.deepEqual(errors, []);
    console.log("Setup, login, modules, typing/undo, scroll, highlighting, HTML escaping, tab and save PASS");
  } finally {
    await browser.close();
  }
})().catch((e) => {
  console.error(e.message.slice(0, 400));
  process.exit(1);
});
