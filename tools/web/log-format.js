customElements.whenDefined("esp-log").then(() => {
  const prototype = customElements.get("esp-log").prototype;
  const render = prototype.render;
  const ansiStyle = /\x1b\[[0-9;:]*m/g;

  prototype.render = function () {
    for (const entry of this.logs) {
      entry.tag = entry.tag.replace(ansiStyle, "");
      entry.detail = entry.detail.replace(ansiStyle, "");
    }
    return render.call(this);
  };
});

customElements.whenDefined("esp-entity-table").then(() => {
  const prototype = customElements.get("esp-entity-table").prototype;
  const updated = prototype.updated;
  const control = prototype.control;
  const prefix = /^ESPHome HEMS\s+/i;
  const displayNames = {
    "EV Leistungsbegrenzung": "EV Leistungslimit",
    "EG1 \u00a714a Leistungslimit": "EG1 Leistungslimit",
    "EG2 \u00a714a Leistungslimit": "EG2 Leistungslimit",
    "EV Effektiver Sollwert": "EV Leistungslimit Stellwert",
  };
  prototype.control = function (entity) {
    if (entity.domain === "number" && entity.name.replace(prefix, "") === "EV Leistungsbegrenzung") {
      const details = this.entities.find(candidate => candidate.domain === "text_sensor" &&
        candidate.name.replace(prefix, "") === "Budget-Details");
      let active = false;
      try {
        active = JSON.parse(details?.value ?? details?.state).active === true;
      } catch {}
      if (active) {
        const value = document.createElement("span");
        value.textContent = entity.state ?? `${entity.value} ${entity.uom ?? "W"}`;
        value.setAttribute("title", "Automatische Zuteilung");
        return value;
      }
    }
    return control.call(this, entity);
  };
  const hiddenDiagnostics = new Set([
    "Budget-Details",
    "Battery Budget Reservation",
    "Battery Priority Charge Target",
    "Battery Priority OutWRte",
    "EV Solar Support",
    "Storage Revert Time",
    "CSMB Anfragealter",
    "CSMB CRC Fehler",
    "CSMB Stromantwortalter",
    "EV Effektiver Sollwert",
    "EV Ladeabbrueche 5min",
    "EV Messwertalter",
  ]);
  const hiddenEntities = new Set([
    "button:Storage Test Pause 180s",
    "button:Storage Test Resume",
  ]);
  const advancedEntities = new Set([
    "switch:Budget dynamische Freigabe",
    "number:Budget dynamische Reserve",
    "button:EV Sperre zuruecksetzen",
    "text_sensor:Storage Writer Status",
  ]);
  const isHidden = (entity, showAll) => {
    const name = entity?.name?.replace(prefix, "") ?? "";
    const key = `${entity?.domain}:${name}`;
    return entity?.domain === "sensor" && hiddenDiagnostics.has(name) ||
      entity?.domain === "text_sensor" && name === "Budget-Details" ||
      hiddenEntities.has(key) || !showAll && advancedEntities.has(key);
  };
  const entityIcons = {
    "EV Sperre zuruecksetzen": "mdi:lock-reset",
    "Battery Budget Reservation": "mdi:battery-lock",
    "Battery Priority Charge Target": "mdi:battery-charging-100",
    "Battery Priority OutWRte": "mdi:battery-arrow-up",
    "CSMB Anfragealter": "mdi:timer-outline",
    "CSMB CRC Fehler": "mdi:alert-circle-outline",
    "CSMB Stromantwortalter": "mdi:timer-outline",
    "EV Effektiver Sollwert": "mdi:current-ac",
    "EV Ladeabbrueche 5min": "mdi:counter",
    "EV Messwertalter": "mdi:timer-outline",
    "EV Solar Support": "mdi:solar-power-variant",
    "Storage Revert Time": "mdi:timer-sand",
    "Storage Writer Status": "mdi:database-check-outline",
    "EV Regelstatus": "mdi:state-machine",
    "CSMB Letzte Stromantwort": "mdi:message-reply-text-outline",
  };
  const domainIcons = {
    sensor: "mdi:gauge",
    binary_sensor: "mdi:checkbox-marked-circle-outline",
    text_sensor: "mdi:information-outline",
    switch: "mdi:toggle-switch",
    button: "mdi:gesture-tap-button",
    number: "mdi:tune",
    select: "mdi:form-select",
    text: "mdi:form-textbox",
    light: "mdi:lightbulb",
    fan: "mdi:fan",
    cover: "mdi:window-shutter",
    climate: "mdi:thermostat",
    lock: "mdi:lock",
    valve: "mdi:valve",
    date: "mdi:calendar",
    time: "mdi:clock-outline",
    datetime: "mdi:calendar-clock",
    update: "mdi:update",
  };

  const power = value => typeof value === "number" && Number.isFinite(value)
    ? `${(value / 1000).toLocaleString("de-DE", {minimumFractionDigits: 2, maximumFractionDigits: 2})} kW`
    : "unbekannt";
  const element = (tag, className, text) => {
    const node = document.createElement(tag);
    node.className = className;
    if (text !== undefined) node.textContent = text;
    return node;
  };
  const renderBudget = (row, entity) => {
    let data;
    try { data = JSON.parse(entity?.value ?? entity?.state); } catch { data = null; }
    if (!data || typeof data.active !== "boolean" || (data.active && !Array.isArray(data.consumers))) {
      row.removeAttribute("data-hems-budget");
      row.querySelector(".hems-budget")?.remove();
      return;
    }
    const cell = row.children[2];
    let panel = cell.querySelector(".hems-budget");
    if (!panel) {
      panel = element("section", "hems-budget");
      panel.setAttribute("aria-label", "Lastverteilung");
      cell.appendChild(panel);
    }
    row.setAttribute("data-hems-budget", "");
    panel.replaceChildren();
    if (!data.active) {
      panel.appendChild(element("span", "hems-budget-state", "Kein Limit aktiv"));
      return;
    }
    const consumers = [...data.consumers].sort((first, second) => first.priority - second.priority);
    const active = consumers.filter(item => item.enabled);
    const measured = active.length && active.every(item => typeof item.measured === "number")
      ? active.reduce((sum, item) => sum + item.measured, 0) : null;
    const title = element("div", "hems-budget-heading");
    title.append(element("strong", "", `Budget ${power(data.budget)}`),
      element("span", "hems-budget-state", data.status));
    panel.appendChild(title);
    panel.appendChild(element("div", "hems-budget-meta",
      `${data.source} ${power(data.grid)} + Erzeugung ${power(data.generation)}${data.generation_valid ? "" : " (Daten alt)"}`));
    const track = element("div", "hems-budget-track");
    track.setAttribute("role", "meter");
    track.setAttribute("aria-label", "Gemessener Verbrauch zum Budget");
    track.setAttribute("aria-valuemin", "0");
    track.setAttribute("aria-valuemax", String(Math.max(1, data.budget)));
    if (measured !== null) track.setAttribute("aria-valuenow", String(measured));
    else track.setAttribute("aria-valuetext", "Messwerte unvollstaendig");
    const fill = element("div", "hems-budget-fill");
    fill.style.width = `${measured === null ? 0 : Math.min(100, 100 * measured / Math.max(1, data.budget))}%`;
    if (measured > data.budget) fill.classList.add("hems-budget-overload");
    track.appendChild(fill);
    panel.append(track, element("div", "hems-budget-meta", `Verbrauch ${power(measured)}`));
    for (const consumer of consumers) {
      const line = element("div", "hems-budget-consumer");
      const heading = element("div", "hems-budget-heading");
      heading.append(element("strong", "", `P${consumer.priority} ${consumer.name}`),
        element("span", "", consumer.enabled ? `${power(consumer.measured)} / ${power(consumer.share)}` : "getrennt"));
      line.appendChild(heading);
      if (consumer.enabled) {
        const meter = element("div", "hems-budget-track hems-budget-consumer-track");
        const allowance = element("div", "hems-budget-allowance");
        allowance.style.width = `${Math.min(100, 100 * consumer.share / Math.max(1, consumer.maximum))}%`;
        const usage = element("div", "hems-budget-fill");
        usage.style.width = `${typeof consumer.measured === "number" ? Math.min(100, 100 * consumer.measured / Math.max(1, consumer.maximum)) : 0}%`;
        if (consumer.measured > consumer.share) usage.classList.add("hems-budget-overload");
        meter.append(allowance, usage);
        meter.title = `Ist / Zuteilung; Deckel ${power(consumer.maximum)}`;
        line.append(meter, element("div", "hems-budget-meta",
          `${consumer.feedback_label} ${power(consumer.feedback)} · ${consumer.status}`));
      }
      panel.appendChild(line);
    }
    panel.appendChild(element("div", "hems-budget-meta", "Ist / Zuteilung"));
  };

  prototype.updated = function (changedProperties) {
    updated?.call(this, changedProperties);
    if (!this.renderRoot.querySelector("#hems-local-display-budget")) {
      const style = document.createElement("style");
      style.id = "hems-local-display-budget";
      style.textContent = ":host .entity-row > :nth-child(2) { white-space: normal; overflow-wrap: anywhere; " +
        "text-overflow: clip; line-height: 1.35; padding-block: 8px; } " +
        ":host .entity-row[data-hems-hidden] { display: none; }" +
        ":host .tab-header[data-hems-hidden], :host .tab-container[data-hems-hidden] { display: none; }" +
        ":host .entity-row[data-hems-budget] { display:grid; grid-template-columns:28px minmax(0,1fr); gap:6px 12px; align-items:start; }" +
        ":host .entity-row[data-hems-budget] > :nth-child(2) { width:auto; text-align:left; padding:0; }" +
        ":host .entity-row[data-hems-budget] > :nth-child(3) { grid-column:2; min-width:0; width:auto; }" +
        ":host .entity-row[data-hems-budget] > :nth-child(3) > :not(.hems-budget) { display:none; }" +
        ".hems-budget { min-width:0; width:100%; max-width:440px; text-align:left; padding:6px 0; font-size:13px; line-height:1.4; }" +
        ".hems-budget-heading { display:flex; justify-content:space-between; gap:8px; flex-wrap:wrap; }" +
        ".hems-budget-meta { font-size:11px; opacity:.8; overflow-wrap:anywhere; }" +
        ".hems-budget-state { font-weight:600; }" +
        ".hems-budget-track { position:relative; height:6px; margin:5px 0 3px; background:#8883; overflow:hidden; }" +
        ".hems-budget-fill { position:absolute; inset:0 auto 0 0; background:#168477; }" +
        ".hems-budget-allowance { position:absolute; inset:0 auto 0 0; background:#438dd866; border-right:2px solid #438dd8; box-sizing:border-box; }" +
        ".hems-budget-overload { background:#cf4545; }" +
        ".hems-budget-consumer { padding-top:6px; margin-top:6px; border-top:1px solid #8883; }";
      this.renderRoot.appendChild(style);
    }
    const entities = new Map();
    for (const entity of this.entities) {
      entities.set(`${entity.domain}:${entity.name}`, entity);
      entities.set(`${entity.domain}:${entity.name.replace(prefix, "")}`, entity);
      const name = entity.name.replace(prefix, "");
      if (displayNames[name]) entities.set(`${entity.domain}:${displayNames[name]}`, entity);
    }
    for (const row of this.renderRoot.querySelectorAll(".entity-row")) {
      let entity;
      let displayName = "";
      for (const node of row.children[1].childNodes) {
        if (node.nodeType !== 3) continue;
        const name = node.data.replace(prefix, "");
        const candidate = entities.get(`${row.domain}:${node.data}`) || entities.get(`${row.domain}:${name}`);
        if (candidate) {
          entity = candidate;
          displayName = candidate.name.replace(prefix, "");
        }
        if (name) node.data = displayNames[name] ?? name;
      }
      row.toggleAttribute("data-hems-hidden", isHidden(entity, this.show_all));
      if (displayName === "Budget-Verteilung") renderBudget(row, entities.get("text_sensor:Budget-Details"));
      else {
        row.removeAttribute("data-hems-budget");
        row.querySelector(".hems-budget")?.remove();
      }
      const cell = row.children[0];
      const icons = [...cell.querySelectorAll("iconify-icon")];
      let fallback = icons.find(icon => icon.hasAttribute("data-hems-fallback"));
      if (icons.some(icon => !icon.hasAttribute("data-hems-fallback"))) {
        fallback?.remove();
        continue;
      }
      if (!fallback) {
        fallback = document.createElement("iconify-icon");
        fallback.setAttribute("data-hems-fallback", "");
        fallback.setAttribute("height", "24px");
        cell.appendChild(fallback);
      }
      const icon = entity?.icon || entityIcons[displayName] ||
        (displayName.startsWith("FBH ") ? "mdi:thermometer" : domainIcons[row.domain]) || "mdi:information-outline";
      fallback.setAttribute("icon", icon);
      fallback.setAttribute("title", displayNames[displayName] || displayName || row.domain || "Status");
    }
    for (const header of this.renderRoot.querySelectorAll(".tab-header")) {
      const container = header.nextElementSibling;
      if (!container?.classList.contains("tab-container")) continue;
      const hidden = ![...container.querySelectorAll(".entity-row")]
        .some(row => !row.hasAttribute("data-hems-hidden"));
      header.toggleAttribute("data-hems-hidden", hidden);
      container.toggleAttribute("data-hems-hidden", hidden);
    }
  };
});