const {test} = require('node:test');
const assert = require('node:assert/strict');
const {scanView, shortName, allowedWork} = require('../model.cjs');
const {qrHex, eanCode} = require('../pdf.cjs');

test('распознавание исключает посторонние листы и блокирует спорные', () => {
  const manifest = {ready: false, pages: [
    {stem: 'blank', blank: true},
    {stem: 'photo', identity: {type: ''}},
    {stem: 'known', identity: {type: 'blan1', code: '1234567890128'}},
    {stem: 'uncertain', identity: {}, alignment: {matched: 4}, problem: 'unreadable_identity'}
  ]};
  const view = scanView(manifest);
  assert.deepEqual(view.pages.map(p => p.stem), ['known', 'uncertain']);
  assert.equal(view.disputes, 1);
  assert.equal(view.ready, false);
});
test('проблемы связывания подсвечивают соответствующие страницы', () => {
  const view = scanView({ready: false, pages: [{stem: 'one', identity: {type: 'blan1', code: '123'}}, {stem: 'two', identity: {type: 'blan2', code: '456'}}], linking: {problems: [{code: '456', reason: 'chain_incomplete'}]}});
  assert.equal(view.disputes, 1);
  assert.equal(view.pages[1].disputed, true);
});
test('пустая очередь не готова к отправке', () => assert.equal(scanView({ready: true}).ready, false));
test('ФИО и идентификатор работы', () => {
  assert.equal(shortName({last_name: 'Иванов', first_name: 'Иван', middle_name: 'Иванович'}), 'Иванов И. И.');
  assert.throws(() => allowedWork('../auth.json'));
  assert.equal(allowedWork('12345678-1234-4234-8234-123456789abc'), '12345678-1234-4234-8234-123456789abc');
});
test('QR точно повторяет бинарный протокол сервера', () => {
  const hex = qrHex('12345678-1234-4234-8234-123456789abc', '1234567890128', 'blan1');
  const bytes = Buffer.from(hex, 'hex');
  assert.equal(bytes.length, 32);
  assert.equal(bytes[0], 1);
  assert.equal(bytes.subarray(1,6).toString(), 'blan1');
  assert.equal(bytes.readBigUInt64BE(6), 1234567890128n);
  assert.equal(bytes.subarray(14,30).toString('hex'), '12345678123442348234123456789abc');
  assert.equal(eanCode('1234567890128'), '1234567890128');
});
