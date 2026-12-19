const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const zlib = require("node:zlib");

const script = fs.readFileSync(path.join(__dirname, "../tools/web/log-format.js"), "utf8");

class Log {
  render() { return this.logs; }
}

class EntityTable {
  updated(changedProperties) { this.lastUpdate = changedProperties; }
  control(entity) { return {nativeControl: entity}; }
}

function createIcon() {
  const attributes = new Map();
  return {
    setAttribute: (name, value) => attributes.set(name, value),
    getAttribute: name => attributes.get(name),
    hasAttribute: name => attributes.has(name),
    remove() { this.parent.icons = this.parent.icons.filter(icon => icon !== this); },
  };
}

function createIconCell(icons = []) {
  return {
    icons,
    querySelectorAll() { return this.icons; },
    appendChild(icon) { icon.parent = this; this.icons.push(icon); },
  };
}

function createRenderRoot(rows, headers = []) {
  return {
    styles: [],
    querySelector(selector) { return this.styles.find(style => `#${style.id}` === selector); },
    querySelectorAll: selector => selector === ".tab-header" ? headers : rows,
    appendChild(style) { this.styles.push(style); },
  };
}

function createRow(domain, children) {
  const attributes = new Set();
  return {
    domain,
    children,
    toggleAttribute(name, force) { if (force) attributes.add(name); else attributes.delete(name); },
    hasAttribute: name => attributes.has(name),
    setAttribute(name) { attributes.add(name); },
    removeAttribute(name) { attributes.delete(name); },
    querySelector(selector) { return children[2]?.querySelector?.(selector); },
  };
}

function createDisplayNode() {
  const attributes = new Map();
  const node = {
    children: [], className: "", style: {},
    setAttribute(name, value) { attributes.set(name, value); },
    getAttribute(name) { return attributes.get(name); },
    appendChild(child) { child.parent = this; this.children.push(child); return child; },
    append(...children) { children.forEach(child => this.appendChild(child)); },
    replaceChildren() { this.children = []; },
    querySelector(selector) {
      for (const child of this.children) {
        if (child.className.split(" ").includes(selector.slice(1))) return child;
        const found = child.querySelector(selector);
        if (found) return found;
      }
      return null;
    },
    remove() { this.parent.children = this.parent.children.filter(child => child !== this); },
  };
  node.classList = {add(name) { node.className += ` ${name}`; }};
  return node;
}

vm.runInNewContext(script, {
  document: { createElement: name => ["iconify-icon", "style"].includes(name) ? createIcon() : createDisplayNode() },
  customElements: {
    whenDefined: () => Promise.resolve(),
    get: name => name === "esp-log" ? Log : EntityTable,
  },
});

Promise.resolve().then(() => {
  const log = new Log();
  log.logs = [
    { type: "d", tag: "[eebus_eg:195]\x1b[1;31m[EebusThread]\x1b[0;36m", detail: "\x1b[1mEG1 SPINE data change\x1b[0m" },
    { type: "w", tag: "[test:1]", detail: "unchanged [0] [1] \u00e4" },
    { type: "e", tag: "\x1b[38;2;255;0;0m[test]\x1b[m", detail: "\x1b[1mfirst\nsecond\x1b[22m" },
  ];
  assert.equal(log.render(), log.logs);
  assert.equal(log.logs[0].tag, "[eebus_eg:195][EebusThread]");
  assert.equal(log.logs[0].detail, "EG1 SPINE data change");
  assert.equal(log.logs[1].detail, "unchanged [0] [1] \u00e4");
  assert.equal(log.logs[2].tag, "[test]");
  assert.equal(log.logs[2].detail, "first\nsecond");
  assert.deepEqual(log.logs.map(entry => entry.type), ["d", "w", "e"]);
  const once = JSON.stringify(log.logs);
  log.render();
  assert.equal(JSON.stringify(log.logs), once);

  const table = new EntityTable();
  const name = { nodeType: 3, data: "ESPHome HEMS EG1 Leistung" };
  const device = { nodeType: 3, data: "[Bosch] " };
  const other = { nodeType: 3, data: "Anderes ESPHome HEMS Geraet" };
  const button = { url: "/button/esphome_hems_restart/press" };
  const row = createRow("sensor", [createIconCell(), { childNodes: [device, name, { nodeType: 8, data: "ESPHome HEMS marker" }] }, button]);
  const otherRow = createRow("text_sensor", [createIconCell(), { childNodes: [other] }]);
  table.entities = [{ name: name.data, domain: "sensor", unique_id: "sensor-esphome_hems_eg1_leistung" }];
  table.renderRoot = createRenderRoot([row, otherRow]);
  const originalEntities = JSON.stringify(table.entities);
  const changed = new Map();
  table.updated(changed);
  assert.equal(table.lastUpdate, changed, "upstream update lifecycle is preserved");
  assert.equal(name.data, "EG1 Leistung");
  assert.equal(device.data, "[Bosch] ");
  assert.equal(other.data, "Anderes ESPHome HEMS Geraet");
  assert.equal(row.children[1].childNodes[2].data, "ESPHome HEMS marker", "Lit markers are preserved");
  assert.equal(button.url, "/button/esphome_hems_restart/press");
  assert.equal(JSON.stringify(table.entities), originalEntities, "API names and object IDs must not change");
  table.updated(changed);
  assert.equal(name.data, "EG1 Leistung", "display shortening is idempotent");
  assert.equal(table.renderRoot.styles.length, 1, "readability styles are installed only once");
  assert.ok(table.renderRoot.styles[0].textContent.startsWith(":host .entity-row"), "local styles outrank adopted ESPHome styles");
  assert.ok(table.renderRoot.styles[0].textContent.includes("white-space: normal"), "long labels can wrap");
  assert.ok(table.renderRoot.styles[0].textContent.includes(":host .entity-row[data-hems-hidden] { display: none; }"));
  assert.equal(row.children[0].icons.length, 1, "repeated updates do not duplicate icons");
  assert.equal(row.children[0].icons[0].getAttribute("icon"), "mdi:gauge");
  assert.equal(otherRow.children[0].icons[0].getAttribute("icon"), "mdi:information-outline");
  const upstreamIcon = createIcon();
  upstreamIcon.setAttribute("icon", "mdi:flash");
  row.children[0].appendChild(upstreamIcon);
  table.updated(changed);
  assert.deepEqual(row.children[0].icons, [upstreamIcon], "upstream icons replace fallbacks without duplication");

  const limitNames = [
    ["number", "EV Leistungsbegrenzung", "EV Leistungslimit"],
    ["sensor", "EG1 \u00a714a Leistungslimit", "EG1 Leistungslimit"],
    ["sensor", "EG2 \u00a714a Leistungslimit", "EG2 Leistungslimit"],
    ["sensor", "EV Effektiver Sollwert", "EV Leistungslimit Stellwert"],
  ];
  table.entities = limitNames.map(([domain, label]) => ({domain, name: `ESPHome HEMS ${label}`}));
  const limitRows = table.entities.map(entity => createRow(entity.domain,
    [createIconCell(), {childNodes: [{nodeType: 3, data: entity.name}]}]));
  table.renderRoot.querySelectorAll = () => limitRows;
  const originalLimitEntities = JSON.stringify(table.entities);
  table.updated(changed);
  table.updated(changed);
  limitNames.forEach(([, , label], index) => {
    assert.equal(limitRows[index].children[1].childNodes[0].data, label);
    assert.equal(limitRows[index].children[0].icons[0].getAttribute("title"), label);
  });
  assert.equal(JSON.stringify(table.entities), originalLimitEntities,
    "consistent display names preserve existing control endpoints and entity metadata");

  const cases = [
    ["sensor", "FBH Vorlauf", "mdi:thermometer"],
    ["sensor", "CSMB CRC Fehler", "mdi:alert-circle-outline"],
    ["sensor", "EV Messwertalter", "mdi:timer-outline"],
    ["sensor", "Battery Budget Reservation", "mdi:battery-lock"],
    ["sensor", "EV Solar Support", "mdi:solar-power-variant"],
    ["button", "EV Sperre zuruecksetzen", "mdi:lock-reset"],
    ["text_sensor", "Storage Writer Status", "mdi:database-check-outline"],
    ["select", "Neue Auswahl", "mdi:form-select"],
    ["unknown", "Neuer Status", "mdi:information-outline"],
  ];
  table.entities = cases.map(([domain, label]) => ({domain, name: `ESPHome HEMS ${label}`}));
  const rows = table.entities.map(entity => createRow(entity.domain, [createIconCell(), {childNodes: [{nodeType: 3, data: entity.name}]}]));
  table.renderRoot.querySelectorAll = () => rows;
  const beforeIcons = JSON.stringify(table.entities);
  table.updated(changed);
  cases.forEach(([, label, icon], index) => {
    assert.equal(rows[index].children[0].icons[0].getAttribute("icon"), icon);
    assert.equal(rows[index].children[0].icons[0].getAttribute("title"), label);
  });
  assert.equal(JSON.stringify(table.entities), beforeIcons, "local icon fallbacks do not change HA metadata");

  const hiddenNames = ["Battery Budget Reservation", "Battery Priority Charge Target", "Battery Priority OutWRte", "EV Solar Support", "Storage Revert Time",
    "CSMB Anfragealter", "CSMB CRC Fehler", "CSMB Stromantwortalter", "EV Effektiver Sollwert", "EV Ladeabbrueche 5min", "EV Messwertalter"];
  const visibleNames = ["FBH Vorlauf"];
  table.entities = [...hiddenNames, ...visibleNames].map(label => ({domain: "sensor", name: `ESPHome HEMS ${label}`}));
  table.entities.push({domain: "button", name: "ESPHome HEMS Storage Revert Time"});
  const diagnosticRows = table.entities.map(entity => createRow(entity.domain, [createIconCell(), {childNodes: [{nodeType: 3, data: entity.name}]}]));
  table.renderRoot.querySelectorAll = () => diagnosticRows;
  const beforeHiding = JSON.stringify(table.entities);
  table.updated(changed);
  table.updated(changed);
  diagnosticRows.forEach((diagnosticRow, index) => {
    assert.equal(diagnosticRow.hasAttribute("data-hems-hidden"), index < hiddenNames.length);
  });
  assert.equal(JSON.stringify(table.entities), beforeHiding, "hiding local rows preserves all API entities");
  diagnosticRows[0].children[1].childNodes[0].data = "ESPHome HEMS FBH Vorlauf";
  table.updated(changed);
  assert.equal(diagnosticRows[0].hasAttribute("data-hems-hidden"), false, "reused rows do not retain hidden state");

  const advancedNames = [
    ["switch", "Budget dynamische Freigabe"],
    ["number", "Budget dynamische Reserve"],
    ["button", "EV Sperre zuruecksetzen"],
    ["text_sensor", "Storage Writer Status"],
  ];
  const removedNames = [
    ["button", "Storage Test Pause 180s"],
    ["button", "Storage Test Resume"],
    ["sensor", "EV Effektiver Sollwert"],
    ["sensor", "CSMB CRC Fehler"],
  ];
  table.entities = [...advancedNames, ...removedNames, ["number", "EV Leistungsbegrenzung"]]
    .map(([domain, label]) => ({domain, name: `ESPHome HEMS ${label}`}));
  const visibilityRows = table.entities.map(entity => createRow(entity.domain,
    [createIconCell(), {childNodes: [{nodeType: 3, data: entity.name}]}]));
  table.renderRoot.querySelectorAll = () => visibilityRows;
  const visibilitySnapshot = JSON.stringify(table.entities);
  for (const showAll of [false, true, false]) {
    table.show_all = showAll;
    table.updated(changed);
    table.updated(changed);
    visibilityRows.forEach((visibilityRow, index) => {
      const hidden = index < advancedNames.length ? !showAll : index < advancedNames.length + removedNames.length;
      assert.equal(visibilityRow.hasAttribute("data-hems-hidden"), hidden,
        `row ${index} visibility follows Show all without revealing removed controls`);
    });
  }
  assert.equal(JSON.stringify(table.entities), visibilitySnapshot,
    "visibility changes preserve device entities and control endpoints");

  table.groups = ["Diagnostic", "Configuration", "Fronius", "DI/DO", "System"].map(name => ({name}));
  table.entities = [
    {domain: "text_sensor", name: "ESPHome HEMS Budget-Details", sorting_group: "Diagnostic"},
    {domain: "button", name: "ESPHome HEMS Storage Test Resume", sorting_group: "Configuration"},
    {domain: "button", name: "ESPHome HEMS EV Sperre zuruecksetzen", sorting_group: "Configuration", is_disabled_by_default: true},
    {domain: "text_sensor", name: "ESPHome HEMS Build Time", sorting_group: "System"},
    {domain: "switch", name: "ESPHome HEMS Relay 2", sorting_group: "DI/DO", is_disabled_by_default: true},
    {domain: "sensor", name: "ESPHome HEMS Fronius Grid Power", sorting_group: "Fronius"},
  ];
  const groupingSnapshot = JSON.stringify(table.entities);
  for (const showAll of [false, true, false]) {
    table.show_all = showAll;
    const nativeVisible = showAll ? table.entities : table.entities.filter(entity => !entity.is_disabled_by_default);
    const renderedRows = [];
    const headers = [];
    for (const group of table.groups) {
      const entities = nativeVisible.filter(entity => entity.sorting_group === group.name);
      if (!entities.length) continue;
      const rows = entities.map(entity => createRow(entity.domain,
        [createIconCell(), {childNodes: [{nodeType: 3, data: entity.name}]}]));
      renderedRows.push(...rows);
      const header = createRow(null, []);
      header.name = group.name;
      const container = createRow(null, []);
      container.classList = {contains: name => name === "tab-container"};
      container.querySelectorAll = () => rows;
      header.nextElementSibling = container;
      headers.push(header);
    }
    table.renderRoot = createRenderRoot(renderedRows, headers);
    table.updated(changed);
    table.updated(changed);
    assert.deepEqual(headers.filter(header => !header.hasAttribute("data-hems-hidden")).map(header => header.name), showAll
      ? ["Configuration", "Fronius", "DI/DO", "System"] : ["Fronius", "System"],
    "empty rubrics disappear while native DI/DO visibility and ordering remain intact");
    for (const header of headers) {
      assert.equal(header.hasAttribute("data-hems-hidden"), header.nextElementSibling.hasAttribute("data-hems-hidden"),
        "empty headings and containers are hidden together");
    }
    const diagnostic = headers.find(header => header.name === "Diagnostic");
    diagnostic.nextElementSibling.querySelectorAll()[0].removeAttribute("data-hems-hidden");
    table.entities[0].name = "ESPHome HEMS Visible diagnostic";
    diagnostic.nextElementSibling.querySelectorAll()[0].children[1].childNodes[0].data = table.entities[0].name;
    table.updated(changed);
    assert.equal(diagnostic.hasAttribute("data-hems-hidden"), false, "reused rubrics reappear when a row becomes visible");
    table.entities[0].name = "ESPHome HEMS Budget-Details";
  }
  assert.equal(JSON.stringify(table.entities), groupingSnapshot, "group filtering preserves API metadata");

  const budgetData = {active: true, budget: 7560, grid: 7560, source: "DI1", generation: 0,
    generation_valid: true, status: "Dynamik bereit", consumers: [
      {name: "second", priority: 2, enabled: true, maximum: 11000, share: 5900, measured: 5400, feedback: 5900, feedback_label: "Stellwert", status: "bereit"},
      {name: "first", priority: 1, enabled: true, maximum: 4200, share: 4200, measured: 350, feedback: 4200, feedback_label: "Rueckmeldung", status: "bereit"},
    ]};
  const details = {domain: "text_sensor", name: "ESPHome HEMS Budget-Details", value: JSON.stringify(budgetData)};
  const evLimit = {domain: "number", name: "ESPHome HEMS EV Leistungsbegrenzung", value: "7000", state: "7000 W"};
  const otherLimit = {domain: "number", name: "ESPHome HEMS EV Budget Maximum", value: "11500"};
  table.entities = [evLimit, otherLimit, details];
  const controlsSnapshot = JSON.stringify(table.entities);
  let evDisplay = table.control(evLimit);
  assert.equal(evDisplay.textContent, "7000 W", "automatic allocation is a read-only value, not a slider");
  assert.equal(evDisplay.getAttribute("title"), "Automatische Zuteilung");
  assert.equal(table.control(otherLimit).nativeControl, otherLimit, "operator settings remain editable");
  evLimit.value = "6000";
  evLimit.state = "6000 W";
  assert.equal(table.control(evLimit).textContent, "6000 W", "automatic display follows the current allocation");
  evLimit.value = "7000";
  evLimit.state = "7000 W";
  assert.equal(JSON.stringify(table.entities), controlsSnapshot, "read-only rendering preserves API metadata");
  details.value = '{"active":false}';
  assert.equal(table.control(evLimit).nativeControl, evLimit, "manual control returns when allocation is inactive");
  details.value = "unknown";
  assert.equal(table.control(evLimit).nativeControl, evLimit, "invalid telemetry does not break native rendering");
  table.entities = [evLimit];
  assert.equal(table.control(evLimit).nativeControl, evLimit, "standalone wallbox control works without budget telemetry");
  details.value = JSON.stringify(budgetData);
  const budgetName = {nodeType: 3, data: "ESPHome HEMS Budget-Verteilung"};
  const budgetCell = createDisplayNode();
  const budgetRow = createRow("text_sensor", [createIconCell(), {childNodes: [budgetName]}, budgetCell]);
  const detailRow = createRow("text_sensor", [createIconCell(), {childNodes: [{nodeType: 3, data: details.name}]}, createDisplayNode()]);
  table.entities = [{domain: "text_sensor", name: budgetName.data}, details];
  table.renderRoot.querySelectorAll = () => [budgetRow, detailRow];
  const snapshot = JSON.stringify(table.entities);
  table.updated(changed);
  table.updated(changed);
  let panel = budgetCell.querySelector(".hems-budget");
  assert.equal(budgetCell.children.length, 1, "budget updates never duplicate panels");
  assert.equal(detailRow.hasAttribute("data-hems-hidden"), true, "machine telemetry stays hidden");
  assert.equal(panel.children[0].children[0].textContent, "Budget 7,56 kW");
  assert.equal(panel.children[4].children[0].children[0].textContent, "P1 first", "display follows priority, not registration order");
  assert.equal(panel.children[3].textContent, "Verbrauch 5,75 kW");
  assert.equal(JSON.stringify(table.entities), snapshot, "visualization never mutates API telemetry");
  delete budgetData.consumers[0].measured;
  details.value = JSON.stringify(budgetData);
  table.updated(changed);
  assert.equal(panel.children[3].textContent, "Verbrauch unbekannt", "missing readings are not shown as zero");
  budgetData.consumers[0].measured = 9000;
  details.value = JSON.stringify(budgetData);
  table.updated(changed);
  assert.ok(panel.querySelector(".hems-budget-overload"), "aggregate overload is marked");
  details.value = '{"active":false}';
  table.updated(changed);
  assert.equal(panel.children.length, 1);
  assert.equal(panel.children[0].textContent, "Kein Limit aktiv");
  details.value = "unknown";
  table.updated(changed);
  assert.equal(budgetCell.querySelector(".hems-budget"), null, "invalid telemetry clears old allocation");
  details.value = JSON.stringify(budgetData);
  table.updated(changed);
  budgetName.data = details.name;
  table.updated(changed);
  assert.equal(budgetCell.querySelector(".hems-budget"), null, "reused rows clear old allocation panels");

  if (process.argv[2]) {
    const root = process.argv[2];
    const header = fs.readFileSync(path.join(root, "esphome/components/web_server/server_index_v3.h"), "utf8");
    const array = header.match(/\bINDEX_GZ\s*\[\s*\]\s*[^=]*=\s*\{([^}]+)\}/);
    const unpack = values => zlib.gunzipSync(Buffer.from(values.split(",").filter(value => value.trim()).map(value => Number(value.trim())))).toString();
    const html = unpack(array[1]);
    assert.equal(html.split('<script type="module" src="/0.js"></script>').length - 1, 1);
    const main = fs.readFileSync(path.join(root, "main.cpp"), "utf8");
    const resource = main.match(/ESPHOME_WEBSERVER_JS_INCLUDE\[\d+\][^=]*=\s*\{([^}]+)\}/);
    assert.ok(resource, "embedded JavaScript resource must exist");
    assert.equal(unpack(resource[1]), script.replace(/\r\n/g, "\n"));
  }
  console.log("PASS: ANSI cleanup, local names and icons, diagnostic visibility, unchanged API metadata and controls, repeat rendering, and optional firmware asset check");
});