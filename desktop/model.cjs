const fs = require('node:fs/promises');
const path = require('node:path');
const { randomUUID } = require('node:crypto');
const writes = new Map();

function shortName(user = {}) {
  return [
    user.last_name,
    user.first_name && `${user.first_name[0]}.`,
    user.middle_name && `${user.middle_name[0]}.`,
  ]
    .filter(Boolean)
    .join(' ');
}

function scanView(manifest = {}) {
  const issues = [...(manifest.linking?.problems || []), ...(manifest.protocol?.problems || [])];
  const pages = (manifest.pages || []).filter(
    (p) => !p.blank && !p.superseded_by && (p.problem || p.identity?.type || p.alignment?.matched >= 3),
  );
  const damaged = pages.filter((p) =>
    p.problem || !p.image || !p.identity?.code || !p.identity?.work ||
    p.identity?.source !== 'qr' || !p.identity?.barcodes?.length || p.identity?.conflict,
  ).length + (manifest.unrecognized_pages || 0);
  const disputed = new Set();
  for (const p of pages) {
    if (p.problem || p.identity?.conflict) disputed.add(p.stem);
    for (const issue of issues) {
      const text = JSON.stringify(issue);
      if (text.includes(p.stem) || (p.identity?.code && text.includes(p.identity.code)))
        disputed.add(p.stem);
    }
  }
  if (!manifest.ready && pages.length && !disputed.size) {
    for (const p of pages) disputed.add(p.stem);
  }
  return {
    pages: pages.map((p) => ({
      stem: p.stem,
      code: p.identity?.code || '',
      type: p.identity?.type || '',
      disputed: disputed.has(p.stem),
      problem: p.problem || '',
      fields: disputed.has(p.stem) ? p.fields || {} : {},
      image: `station://scan/${p.stem}?v=${p.image_sha256 || p.original_sha256 || ''}`,
      original: `station://original/${p.stem}`,
    })),
    disputes: disputed.size,
    damaged,
    retry600: damaged > 0,
    ready: Boolean(manifest.ready) && pages.length > 0,
    problems: manifest.problems || [],
  };
}

function atomicJson(file, value) {
  const encoded = JSON.stringify(value);
  const previous = writes.get(file) || Promise.resolve();
  const task = previous
    .catch(() => {})
    .then(async () => {
      await fs.mkdir(path.dirname(file), { recursive: true, mode: 0o700 });
      const temporary = file + '.part-' + randomUUID();
      try {
        const handle = await fs.open(temporary, 'wx', 0o600);
        try {
          await handle.writeFile(encoded);
          await handle.sync();
        } finally {
          await handle.close();
        }
        await fs.rename(temporary, file);
        const directory = await fs.open(path.dirname(file), 'r');
        try {
          await directory.sync();
        } finally {
          await directory.close();
        }
      } finally {
        await fs.rm(temporary, { force: true });
      }
    });
  writes.set(file, task);
  task
    .finally(() => {
      if (writes.get(file) === task) writes.delete(file);
    })
    .catch(() => {});
  return task;
}

async function readJson(file, fallback) {
  try {
    return JSON.parse(await fs.readFile(file, 'utf8'));
  } catch (error) {
    if (error.code === 'ENOENT') return fallback;
    throw error;
  }
}

function allowedWork(id) {
  if (typeof id !== 'string' || !/^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i.test(id))
    throw new Error('Неверная работа');
  return id;
}

module.exports = { shortName, scanView, atomicJson, readJson, allowedWork };

function fieldBounds(geometry, type, field) {
  const points = field.split('.').reduce((value, key) => value?.[key], geometry[type]);
  if (
    !Array.isArray(points) ||
    !points.length ||
    !points.every((p) => Array.isArray(p) && p.length === 2 && p.every(Number.isFinite))
  )
    return null;
  const key =
    type +
    '.' +
    field
      .split('.')
      .filter((p) => !/^\d+$/.test(p))
      .join('.');
  const size = geometry.cell_sizes?.[key] || [geometry.cell_width, geometry.cell_height];
  const fraction = 1 + 2 * (geometry.cell_margin_fraction ?? 0.06);
  const width = Math.max(1, Math.round(size[0] / fraction));
  const height = Math.max(1, Math.round(size[1] / fraction));
  const x = Math.max(0, Math.min(...points.map((p) => Math.round(p[0] - width / 2))) - 4);
  const y = Math.max(0, Math.min(...points.map((p) => Math.round(p[1] - height / 2))) - 4);
  const right = Math.min(
    geometry.ref_width,
    Math.max(...points.map((p) => Math.round(p[0] - width / 2) + width)) + 4,
  );
  const bottom = Math.min(
    geometry.ref_height,
    Math.max(...points.map((p) => Math.round(p[1] - height / 2) + height)) + 4,
  );
  return right > x && bottom > y ? { x, y, width: right - x, height: bottom - y } : null;
}
module.exports.fieldBounds = fieldBounds;
