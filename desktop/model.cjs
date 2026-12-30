const fs = require('node:fs/promises');
const path = require('node:path');

function shortName(user = {}) {
  return [user.last_name, user.first_name && `${user.first_name[0]}.`, user.middle_name && `${user.middle_name[0]}.`].filter(Boolean).join(' ');
}

function scanView(manifest = {}) {
  const issues = [...(manifest.linking?.problems || []), ...(manifest.protocol?.problems || [])];
  const pages = (manifest.pages || []).filter(p => !p.blank && (p.identity?.type || p.alignment?.matched >= 3));
  const disputed = new Set();
  for (const p of pages) {
    if (p.problem || p.identity?.conflict) disputed.add(p.stem);
    for (const issue of issues) {
      const text = JSON.stringify(issue);
      if (text.includes(p.stem) || (p.identity?.code && text.includes(p.identity.code))) disputed.add(p.stem);
    }
  }
  if (!manifest.ready && pages.length && !disputed.size) {
    for (const p of pages) disputed.add(p.stem);
  }
  return {
    pages: pages.map(p => ({stem: p.stem, code: p.identity?.code || '', type: p.identity?.type || '', disputed: disputed.has(p.stem), problem: p.problem || '', fields: p.fields || {}, image: `station://scan/${p.stem}`, original: `station://original/${p.stem}`})),
    disputes: disputed.size,
    ready: Boolean(manifest.ready) && pages.length > 0,
    problems: manifest.problems || []
  };
}

async function atomicJson(file, value) {
  await fs.mkdir(path.dirname(file), {recursive: true, mode: 0o700});
  await fs.writeFile(`${file}.part`, JSON.stringify(value), {mode: 0o600});
  await fs.rename(`${file}.part`, file);
}

async function readJson(file, fallback) {
  try { return JSON.parse(await fs.readFile(file, 'utf8')); }
  catch (error) { if (error.code === 'ENOENT') return fallback; throw error; }
}

function allowedWork(id) {
  if (typeof id !== 'string' || !/^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i.test(id)) throw new Error('Неверная работа');
  return id;
}

module.exports = {shortName, scanView, atomicJson, readJson, allowedWork};
