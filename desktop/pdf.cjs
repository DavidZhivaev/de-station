const { PDFDocument, rgb, degrees } = require('pdf-lib');
const QRCode = require('qrcode');

function qrHex(work, code, type) {
  const data = Buffer.alloc(32);
  data[0] = 1;
  data.write(type, 1, 5, 'ascii');
  data.writeBigUInt64BE(BigInt(code), 6);
  Buffer.from(work.replaceAll('-', ''), 'hex').copy(data, 14);
  return data.toString('hex');
}
function eanCode(code) {
  const base = String(code).slice(0, 12);
  if (!/^\d{12}$/.test(base)) throw new Error('Неверный номер штрихкода');
  const sum = [...base].reduce((sum, digit, i) => sum + Number(digit) * (i % 2 ? 3 : 1), 0);
  return base + ((10 - (sum % 10)) % 10);
}
function barcodeBits(code, ean) {
  const number = eanCode(code);
  return (
    '0'.repeat(ean.quiet) +
    '101' +
    [...number.slice(1, 7)]
      .map((digit, i) => ean.left[ean.parity[number[0]][i]][Number(digit)])
      .join('') +
    '01010' +
    [...number.slice(7)].map((digit) => ean.right[Number(digit)]).join('') +
    '101' +
    '0'.repeat(ean.quiet)
  );
}
async function compose({ templates, issuance, work, plan }) {
  if (
    !templates ||
    (!plan &&
      (!Array.isArray(issuance?.codes) || issuance.codes.length < 1 || issuance.codes.length > 200))
  )
    throw new Error('Неверное описание печати');
  const source = await PDFDocument.load(Buffer.from(templates.pdf, 'base64'));
  const output = await PDFDocument.create();
  const embedCache = new Map();
  const embedded = async (index) => {
    if (!embedCache.has(index)) embedCache.set(index, (await output.embedPdf(source, [index]))[0]);
    return embedCache.get(index);
  };
  async function digits(page, text, x, y, font, center = false) {
    const spec = templates.glyphs[font];
    const width = [...text].reduce((sum, digit) => sum + spec.widths[Number(digit)], 0);
    if (center) x -= width / 2;
    for (const digit of text) {
      const n = Number(digit);
      page.drawPage(await embedded(spec.pages[n]), { x, y: y - 5 });
      x += spec.widths[n];
    }
  }
  const instructions =
    plan?.pages ||
    issuance.codes.flatMap((code) =>
      ['blan1', 'blan2'].map((layout) => ({
        layout,
        code,
        print_number: issuance.print_number,
        rotation: 270,
      })),
    );
  const fallback = plan?.pdf ? await PDFDocument.load(Buffer.from(plan.pdf, 'base64')) : null;
  if (!instructions.length || instructions.length > 10000)
    throw new Error('Неверное число страниц');
  for (const instruction of instructions) {
    if (instruction.source !== undefined) {
      if (
        !fallback ||
        !Number.isInteger(instruction.source) ||
        instruction.source < 0 ||
        instruction.source >= fallback.getPageCount()
      )
        throw new Error('Страница не найдена');
      const [copy] = await output.copyPages(fallback, [instruction.source]);
      output.addPage(copy);
      continue;
    }
    const { code, layout: type } = instruction;
    if (!/^\d{13}$/.test(code) || eanCode(code) !== code)
      throw new Error('Неверная контрольная цифра номера');
    const index = instruction.template ?? templates.layouts[type];
    if (!Number.isInteger(index) || index < 0 || index >= source.getPageCount())
      throw new Error('Шаблон не найден');
    const base = await embedded(index);
    const page = output.addPage([base.width, base.height]);
    page.drawPage(base);
    for (const slot of templates.slots.filter((s) => s.page === index)) {
      if (slot.kind === 'qr') {
        const qr = QRCode.create(qrHex(work, code, type), { errorCorrectionLevel: 'Q' });
        const unit = slot.size / (qr.modules.size + 8);
        for (let y = 0; y < qr.modules.size; y++) {
          for (let x = 0; x < qr.modules.size; x++) {
            if (qr.modules.get(y, x))
              page.drawRectangle({
                x: slot.x + (x + 4) * unit,
                y: slot.y + (qr.modules.size - y + 3) * unit,
                width: unit,
                height: unit,
                color: rgb(0, 0, 0),
                borderWidth: 0,
              });
          }
        }
      } else if (slot.kind === 'barcode') {
        const ean = templates.ean;
        const bits = barcodeBits(code, ean);
        const fth = ean.font_size * 1.2;
        for (let i = 0; i < bits.length; i++) {
          if (bits[i] !== '1') continue;
          const shifted = i + 9 - ean.quiet;
          const offset =
            (shifted > 12 && shifted < 55) || (shifted > 57 && shifted < 101) ? fth : 0;
          let end = i + 1;
          while (end < bits.length && bits[end] === '1') {
            const next = end + 9 - ean.quiet;
            const nextOffset = (next > 12 && next < 55) || (next > 57 && next < 101) ? fth : 0;
            if (nextOffset !== offset) break;
            end++;
          }
          page.drawRectangle({
            x: slot.x + i * ean.bar_width,
            y: slot.y + offset,
            width: (end - i) * ean.bar_width,
            height: ean.bar_height - offset,
            color: rgb(0, 0, 0),
            borderWidth: 0,
          });
          i = end - 1;
        }
        const number = eanCode(code);
        await digits(
          page,
          number[0],
          slot.x + (ean.quiet - 8) * ean.bar_width,
          slot.y + 0.2 * fth,
          'Overpass',
        );
        await digits(
          page,
          number.slice(1, 7),
          slot.x + (24 + ean.quiet) * ean.bar_width,
          slot.y + 0.2 * fth,
          'Overpass',
          true,
        );
        await digits(
          page,
          number.slice(7),
          slot.x + (71 + ean.quiet) * ean.bar_width,
          slot.y + 0.2 * fth,
          'Overpass',
          true,
        );
        page.drawRectangle({
          x: slot.x - 3,
          y: slot.y - 3,
          width: bits.length * ean.bar_width - 3,
          height: ean.bar_height + 6,
          borderWidth: 0.5,
          borderColor: rgb(0, 0, 0),
          borderDashArray: [0.3, 2],
          opacity: 0,
          borderOpacity: 1,
        });
      } else if (slot.kind === 'cells') {
        const text =
          slot.field === 'blan2.page'
            ? String(instruction.print_number ?? '')
            : slot.field?.endsWith('.next')
              ? instruction.next_code || ''
              : '';
        if (text.length > slot.n || !/^\d*$/.test(text)) throw new Error('Неверное значение поля');
        for (let i = 0; i < text.length; i++) {
          const digit = Number(text[i]);
          const spec = templates.glyphs.ArialRegular;
          await digits(
            page,
            text[i],
            slot.x + slot.pitch * i + slot.bw / 2,
            slot.y + slot.bh / 2 + spec.offsets[digit],
            'ArialRegular',
            true,
          );
        }
      }
    }
    page.setRotation(degrees(instruction.rotation || 0));
  }
  return output.save();
}
module.exports = { compose, qrHex, eanCode, barcodeBits };
