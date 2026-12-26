#!/usr/bin/env node
"use strict";

const fs = require("fs");
const path = require("path");

const root = path.resolve(__dirname, "..");
const webroot = path.join(root, "module", "webroot");
const htmlPath = path.join(webroot, "index.html");
const jsPath = path.join(webroot, "app.js");

const html = fs.readFileSync(htmlPath, "utf8");
const js = fs.readFileSync(jsPath, "utf8");

const errors = [];

// 1. Collect all id="..." attributes in index.html and check for duplicates
const idCounts = new Map();
for (const m of html.matchAll(/\bid\s*=\s*["']([^"']+)["']/g)) {
  const id = m[1];
  idCounts.set(id, (idCounts.get(id) || 0) + 1);
}
for (const [id, count] of idCounts.entries()) {
  if (count > 1) {
    errors.push(`Duplicate id="${id}" in index.html (${count} occurrences)`);
  }
}

// 2. Verify local stylesheet/script asset references exist
for (const m of html.matchAll(/\b(?:href|src)\s*=\s*["']([^"']+)["']/g)) {
  const ref = m[1];
  if (/^(?:https?:|data:|mailto:|#)/i.test(ref)) continue;
  const cleanRef = ref.split("?")[0].split("#")[0];
  const full = path.join(webroot, cleanRef);
  if (!fs.existsSync(full)) {
    errors.push(`Missing referenced asset in index.html: ${ref}`);
  }
}

// 3. Verify every $("id") and getElementById("id") in app.js exists in index.html
const usedIds = new Set();
for (const m of js.matchAll(/\$\(\s*["']([^"']+)["']\s*\)/g)) {
  usedIds.add(m[1]);
}
for (const m of js.matchAll(/getElementById\(\s*["']([^"']+)["']\s*\)/g)) {
  usedIds.add(m[1]);
}
for (const id of usedIds) {
  if (!idCounts.has(id)) {
    errors.push(`app.js references missing DOM id="${id}"`);
  }
}

// 4. Verify required v1.3.0 DOM IDs
const requiredIds = [
  "phase-badge",
  "toggle-enabled",
  "toggle-rt",
  "sub-rt",
  "val-tuning-src",
  "diag-badge",
  "diag-checks",
  "btn-diag",
  "btn-copy-diag",
  "diag-report",
  "raw-json",
];
for (const id of requiredIds) {
  if (!idCounts.has(id)) {
    errors.push(`Missing required DOM id="${id}" in index.html`);
  }
}

if (errors.length > 0) {
  console.error("WebUI DOM check FAILED:");
  for (const e of errors) console.error("  - " + e);
  process.exit(1);
}

console.log(
  `WebUI DOM check OK: ${idCounts.size} HTML IDs, ${usedIds.size} JS refs, ${requiredIds.length} required IDs`
);
