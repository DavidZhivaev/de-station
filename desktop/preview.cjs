const fs = require('node:fs');
const demoImage = process.env.DE_PREVIEW_SCAN
  ? 'data:image/png;base64,' + fs.readFileSync(process.env.DE_PREVIEW_SCAN).toString('base64')
  : '';
const works = [
  ['Диагностическая работа по математике', 'Математика', 'Иванова Е. А.'],
  ['Тренировочный экзамен по русскому языку', 'Русский язык', 'Петрова М. В.'],
  ['Пробный ЕГЭ по физике', 'Физика', 'Смирнов А. С.'],
  ['Итоговая работа за первое полугодие', 'Информатика', 'Кузнецова О. Н.'],
  ['Диагностическая работа. 9 классы', 'Математика', 'Иванова Е. А.'],
  ['Пробный ОГЭ по русскому языку', 'Русский язык', 'Петрова М. В.'],
  ['Проверочная работа по механике', 'Физика', 'Смирнов А. С.'],
  ['Подготовка к экзамену. Вариант 2', 'Информатика', 'Кузнецова О. Н.'],
].map(([title, subject_name, creator_name], i) => ({
  id: `11111111-1111-4111-8111-${String(i).padStart(12, '0')}`,
  title,
  subject_name,
  creator_name,
}));
const state = {
  initialized: true,
  authenticated: true,
  user: 'Иванова Е. А.',
  selected: works[0],
  equipment: {
    scanner: { selected: 'Canon DR-C240' },
    printer: { selected: 'HP LaserJet Pro M428' },
  },
  scan: {
    pages: Array.from({ length: 21 }, (_, i) => ({
      stem: String(i),
      code: String(3581198541120 + i),
      type: 'blan1',
      demo: true,
      demoImage,
      disputed: [4, 12].includes(i),
      fields: {
        next: [...'3581198541120'].map((digit, index) => ({
          probs: index === 4 ? { 1: 0.61, 7: 0.26, 6: 0.09 } : { [digit]: 0.99 },
          disagreement: index === 4,
        })),
      },
      crops: process.env.DE_PREVIEW_FIELD
        ? {
            next: {
              url:
                'data:image/png;base64,' +
                fs.readFileSync(process.env.DE_PREVIEW_FIELD).toString('base64'),
            },
          }
        : {},
    })),
    disputes: 2,
    ready: false,
  },
  groups: ['11 А', '11 Б', '11 В', '11 Г', '11 Д', '11 Е'].map((label, i) => ({
    id: i + 1,
    label,
    kind: 'class',
    people_count: [28, 27, 30, 26, 29, 25][i],
    status: 'ready',
    last_printed_at: i < 2 ? '2026-12-30T06:42:00Z' : null,
  })),
  history: [
    'Печать завершена',
    'PDF сохранён в Загрузки',
    'Сканирование завершено',
    'Отправка материалов',
    'Подтверждён спорный бланк',
    'Сканирование завершено',
    'Ошибка подключения к сканеру',
    'Выбрана работа',
    'Выполнен вход',
    'Программа запущена',
  ].map((event, i) => ({
    event,
    time: new Date(Date.parse('2026-12-30T07:15:00Z') - i * 143000).toISOString(),
    details: '',
  })),
};
module.exports.call = async (action, data) => {
  if (action === 'works') return { ok: true, result: { items: works, next: null } };
  if (action === 'select')
    state.selected = works.find((w) => w.id === data.work.id) || state.selected;
  if (action === 'verify')
    return { ok: false, error: 'Демонстрационный режим. Номер не найден в выбранной работе' };
  if (action === 'print' || action === 'exportHistory')
    return { ok: true, result: { message: 'Пример интерфейса. Документ не отправлялся' } };
  return { ok: true, result: state };
};
