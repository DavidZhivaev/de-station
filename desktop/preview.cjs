const fs = require('node:fs');
const previewPages = process.env.DE_PREVIEW_PAGES
  ? JSON.parse(fs.readFileSync(process.env.DE_PREVIEW_PAGES, 'utf8'))
  : [];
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
  parallel_name: '11 класс',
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
      code: previewPages[i % previewPages.length]?.code || String(3581198541120 + i),
      type: 'blan1',
      demo: true,
      demoImage: previewPages.length
        ? 'data:image/png;base64,' + fs.readFileSync(previewPages[i % previewPages.length].image).toString('base64')
        : demoImage,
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
    damaged: 2,
    ready: false,
  },
  groups: ['11 А', '11 Б', '11 В', '11 Г', '11 Д', '11 Е'].map((label, i) => ({
    id: i + 1,
    label,
    kind: 'class',
    people_count: [28, 27, 30, 26, 29, 25][i],
    status: 'ready',
    last_printed_at: i < 2 ? '2026-12-30T06:42:00Z' : null,
    printed_by: i < 2 ? 'Иванова Е. А.' : 'Не печатали',
    registration: [28, 27, 30, 26, 29, 25][i],
    extra: 10,
    materials: [28, 27, 30, 26, 29, 25][i] + 2,
    total: [28, 27, 30, 26, 29, 25][i] * 2 + 12,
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
state.devices = [
  {
    id: 'scanner',
    name: 'Canon imageFORMULA DR-C240',
    type: 'Сканер',
    connected_at: '2026-12-30T09:10:00Z',
  },
  {
    id: 'printer',
    name: 'HP LaserJet Pro M428',
    type: 'Принтер',
    connected_at: '2026-12-30T09:12:00Z',
  },
];
state.protocol = {
  work_id: state.selected.id,
  rows: state.groups.map((group, i) => ({
    ...group,
    group_id: group.id,
    received: i < 2 ? group.people_count : 0,
    declared: group.people_count,
    blanks: i < 2 ? group.people_count * 2 + 1 : 0,
    updated_at: i < 2 ? '2026-12-30T07:15:00Z' : null,
    uploader: i < 2 ? 'Иванова Е. А.' : '',
    registration: i < 2 ? group.people_count : 0,
    extra: i < 2 ? group.people_count : 0,
    materials: 0,
    has_protocol: i < 2,
  })),
};
state.trials = [
  'Анонимный с тестовой частью',
  'Неанонимный с тестовой частью',
  'Анонимный без тестовой части',
  'Неанонимный без тестовой части',
  'Дополнительный бланк решений',
].map((name, id) => ({
  id,
  name,
  ready: true,
  size: [438118, 471772, 246319, 275887, 204075][id],
}));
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
