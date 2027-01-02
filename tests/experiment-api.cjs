const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../extension/experiments/implementation.js'), 'utf8');
const observers = {};
let activeReads = 0;
let maxActiveReads = 0;
let readFailure = false;
let failNever = false;
let consoleErrors = 0;
const calendarItems = new Map();
const calendarReadCounts = new Map();
const calendarReadGates = new Map();
const consoleLines = [];
const mockConsole = {
  error: (...args) => { consoleErrors++; },
  log: (...args) => { consoleLines.push(args.join(' ')); },
};
function dt(value) {
  const result = new Date(value);
  result.isDate = false;
  result.timezone = { tzid: 'UTC', isFloating: false };
  result.getInTimezone = () => result;
  result.clone = () => dt(value);
  result.compare = other => result.getTime() - other.getTime();
  return result;
}
function floatingDt(value, timezone = { tzid: 'floating', isFloating: true }) {
  const match = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d{1,3}))?$/.exec(value);
  if (!match) throw new Error(`invalid floating test datetime: ${value}`);
  const [, year, month, day, hour, minute, second, fraction = '0'] = match;
  const fields = {
    year: Number(year), month: Number(month) - 1, day: Number(day),
    hour: Number(hour), minute: Number(minute), second: Number(second),
    millisecond: Number(fraction.padEnd(3, '0'))
  };
  // The Date's epoch is only used by the test provider's range-overlap
  // comparison. Serialization must use the explicit fields above and must
  // never ask Thunderbird to convert this floating value to UTC.
  const result = new Date(Date.UTC(fields.year, fields.month, fields.day,
    fields.hour, fields.minute, fields.second, fields.millisecond));
  Object.assign(result, fields, {
    isDate: false,
    timezone,
    getInTimezone() { throw new Error('floating date-time must not be converted to another timezone'); },
    clone() { return floatingDt(value); },
    compare(other) { return this.getTime() - other.getTime(); }
  });
  return result;
}
function dateOnly(value) {
  const [year, month, day] = value.split('-').map(Number);
  const result = new Date(Date.UTC(year, month - 1, day));
  Object.assign(result, {
    year, month: month - 1, day, hour: 0, minute: 0, second: 0, millisecond: 0,
    isDate: true,
    timezone: { tzid: 'floating', isFloating: true },
    getInTimezone() { throw new Error('DATE value must not be converted to a timezone'); },
    clone() { return dateOnly(value); },
    compare(other) { return this.getTime() - other.getTime(); }
  });
  return result;
}
function makeTestEvent(id, startDate, endDate) {
  return {
    id, title: id, isTodo: false, recurrenceInfo: null,
    startDate, endDate, calendar,
    descriptionText: '',
    getProperty() { return ''; }
  };
}
const event = {
  id: 'evt-1', title: 'Test event', isTodo: false, recurrenceInfo: null,
  startDate: dt('2026-11-20T10:00:00Z'),
  endDate: dt('2026-11-20T11:00:00Z'),
  descriptionText: 'abcdefghijk',
  getProperty(name) { return name === 'LOCATION' ? 'Somewhere' : ''; },
};
function makeCalendar(id, delayMs = 10) {
  return {
    id, name: id, type: 'local',
    getProperty(name) { return name === 'disabled' ? false : name === 'color' ? '#123456' : ''; },
    getItems() {
      if (readFailure) throw new Error('provider offline');
      const gate = calendarReadGates.get(id);
      const items = calendarItems.has(id) ? calendarItems.get(id) : [event];
      return {
        async *[Symbol.asyncIterator]() {
          activeReads++;
          maxActiveReads = Math.max(maxActiveReads, activeReads);
          calendarReadCounts.set(id, (calendarReadCounts.get(id) || 0) + 1);
          try {
            if (gate) {
              gate.signalStarted();
              await gate.promise;
            }
            if (failNever) await new Promise(() => {});
            await new Promise(resolve => setTimeout(resolve, delayMs));
            yield items;
          } finally {
            activeReads--;
          }
        }
      };
    }
  };
}
const calendar = makeCalendar('calendar-1');
event.calendar = calendar;
const manager = {
  getCalendars: () => [calendar],
  addCalendarObserver(observer) { observers.calendar = observer; },
  removeCalendarObserver() {},
  addObserver(observer) { observers.manager = observer; },
  removeObserver() {}
};
const cal = {
  manager,
  iterate: { streamValues(stream) { return stream; } },
  dtz: {
    UTC: 'UTC',
    jsDateToDateTime(date) { return date; },
    dateTimeToJsDate(date) { return date; }
  }
};
class ExtensionAPI {}
class EventManager {
  constructor({ register }) { this.register = register; }
  api() {
    return { addListener: listener => this.register({ async: (...args) => listener(...args) }) };
  }
}
const ExtensionCommon = { ExtensionAPI, EventManager };
const context = {
  ChromeUtils: {
    importESModule(url) {
      if (url.includes('ExtensionCommon')) return { ExtensionCommon };
      if (url.includes('calUtils')) return { cal };
      if (url.includes('Timer')) return { setTimeout, clearTimeout };
      throw new Error(`unexpected import ${url}`);
    },
    generateQI: () => () => ({}),
  },
  Ci: { calISchedulingSupport: function SchedulingSupport() {}, calICalendar: {
    ITEM_FILTER_TYPE_EVENT: 1,
    ITEM_FILTER_TYPE_TODO: 2,
    ITEM_FILTER_CLASS_OCCURRENCES: 4,
    ITEM_FILTER_COMPLETED_ALL: 8,
  } },
  Services: { obs: { notifyObservers() {} } },
  console: mockConsole,
  Date, Set, Map, Promise, String, Number, Boolean, Math, Error, Array,
  TextEncoder, performance,
  setTimeout, clearTimeout,
};
vm.createContext(context);
vm.runInContext(source, context);
const ApiClass = context.tbCalendarBridge;
const api = new ApiClass().getAPI({}).tbCalendarBridge;

(async () => {
  const start = '2026-11-20T00:00:00.000Z';
  const end = '2026-11-22T00:00:00.000Z';
  const options = {
    includeDescriptions: true, includeLocations: true,
    truncateDescriptions: true, truncateLocations: true,
    maxDescriptionChars: 6, maxLocationChars: 5,
    queryTimeoutSeconds: 5, enableDebugLogs: false, useCache: true
  };
  const first = await api.getSnapshot(start, end, options);
  if (first.calendars[0].events[0].description !== 'abcde…') throw new Error('description truncation failed');
  if (first.calendars[0].events[0].location !== 'Some…') throw new Error('location truncation failed');
  if (first.calendars[0].status !== 'ok') throw new Error('successful status missing');

  // Floating DATE-TIME values are wall-clock fields, not UTC instants. Cover
  // ordinary winter time, the spring-forward boundary, the repeated autumn
  // hour, a multi-day event spanning the spring change, and fractional seconds.
  // getInTimezone() intentionally throws for these mocks: accidental UTC
  // conversion must fail this test rather than silently shift their times.
  const floatingEvents = [
    makeTestEvent('floating-winter', floatingDt('2026-01-15T09:15:00'), floatingDt('2026-01-15T09:45:00')),
    makeTestEvent('floating-spring-after-transition', floatingDt('2026-03-29T03:30:00'), floatingDt('2026-03-29T04:00:00')),
    makeTestEvent('floating-autumn-repeated-hour', floatingDt('2026-10-25T01:30:00'), floatingDt('2026-10-25T02:15:00')),
    makeTestEvent('floating-crosses-spring-transition', floatingDt('2026-03-28T23:30:00'), floatingDt('2026-03-29T03:30:00')),
    makeTestEvent('floating-fractional-seconds', floatingDt('2026-06-01T12:34:56.125'), floatingDt('2026-06-01T12:35:56.875')),
    // Thunderbird exposes floating semantics through timezone.isFloating and
    // the special `floating` tzid across different wrappers/versions.
    makeTestEvent('floating-isFloating-only',
      floatingDt('2026-06-02T10:00:00', { tzid: 'Europe/London', isFloating: true }),
      floatingDt('2026-06-02T11:00:00', { tzid: 'Europe/London', isFloating: true })),
    makeTestEvent('floating-tzid-only',
      floatingDt('2026-06-03T10:00:00', { tzid: 'floating' }),
      floatingDt('2026-06-03T11:00:00', { tzid: 'floating' })),
    // Start and end metadata are evaluated independently, so a provider
    // exposing mixed timezone semantics cannot accidentally mark both alike.
    makeTestEvent('mixed-endpoint-semantics',
      floatingDt('2026-06-04T09:00:00'), dt('2026-06-04T10:00:00Z')),
    // The same display time can also be represented as an absolute instant.
    // This one must retain the existing UTC-normalisation behaviour.
    makeTestEvent('timezone-qualified', dt('2026-07-20T09:00:00+02:00'), dt('2026-07-20T10:00:00+02:00')),
    makeTestEvent('all-day-date', dateOnly('2026-05-10'), dateOnly('2026-05-11'))
  ];
  calendarItems.set('calendar-1', floatingEvents);
  const floatingSnapshot = await api.getSnapshot(
    '2026-01-01T00:00:00.000Z', '2027-01-01T00:00:00.000Z',
    { ...options, enableDebugLogs: false, useCache: false }
  );
  const floatingById = new Map(floatingSnapshot.calendars[0].events.map(value => [value.uid.split(':')[1], value]));
  const expectedFloating = [
    ['floating-winter', '2026-01-15T09:15:00', '2026-01-15T09:45:00'],
    ['floating-spring-after-transition', '2026-03-29T03:30:00', '2026-03-29T04:00:00'],
    ['floating-autumn-repeated-hour', '2026-10-25T01:30:00', '2026-10-25T02:15:00'],
    ['floating-crosses-spring-transition', '2026-03-28T23:30:00', '2026-03-29T03:30:00'],
    ['floating-fractional-seconds', '2026-06-01T12:34:56.125', '2026-06-01T12:35:56.875'],
    ['floating-isFloating-only', '2026-06-02T10:00:00', '2026-06-02T11:00:00'],
    ['floating-tzid-only', '2026-06-03T10:00:00', '2026-06-03T11:00:00']
  ];
  for (const [id, expectedStart, expectedEnd] of expectedFloating) {
    const serialized = floatingById.get(id);
    if (!serialized) throw new Error(`floating event ${id} was not exported`);
    if (serialized.start !== expectedStart || serialized.end !== expectedEnd) {
      throw new Error(`${id} wall-clock time changed: ${serialized.start} – ${serialized.end}`);
    }
    if (serialized.startFloating !== true || serialized.endFloating !== true) {
      throw new Error(`${id} did not preserve its floating-time markers`);
    }
    if (serialized.start.endsWith('Z') || /[+-]\d{2}:?\d{2}$/.test(serialized.start)) {
      throw new Error(`${id} was incorrectly assigned an explicit timezone`);
    }
  }
  const mixedEndpoint = floatingById.get('mixed-endpoint-semantics');
  if (mixedEndpoint.start !== '2026-06-04T09:00:00'
      || mixedEndpoint.end !== '2026-06-04T10:00:00.000Z'
      || mixedEndpoint.startFloating !== true || mixedEndpoint.endFloating !== false) {
    throw new Error('start and end floating-time semantics were not serialised independently');
  }
  const qualified = floatingById.get('timezone-qualified');
  if (qualified.start !== '2026-07-20T07:00:00.000Z'
      || qualified.end !== '2026-07-20T08:00:00.000Z'
      || qualified.startFloating !== false || qualified.endFloating !== false) {
    throw new Error('timezone-qualified event no longer normalises to UTC correctly');
  }
  const allDay = floatingById.get('all-day-date');
  if (allDay.start !== '2026-05-10' || allDay.end !== '2026-05-11'
      || allDay.allDay !== true || allDay.startFloating !== false) {
    throw new Error('all-day DATE values were changed by floating-time handling');
  }
  // Restore the ordinary fixture for the rest of the observer/cache tests.
  calendarItems.delete('calendar-1');
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });

  readFailure = true;
  const second = await api.getSnapshot(start, end, { ...options, useCache: false });
  if (!second.calendars[0].stale) throw new Error('failed read was not marked stale');
  if (second.calendars[0].events.length !== 1) throw new Error('last-known-good events were not preserved');
  if (second.calendars[0].error !== 'provider offline') throw new Error('provider error not recorded');
  if (consoleErrors !== 0) throw new Error('error was logged while debug logging was disabled');

  readFailure = false;
  observers.calendar.onAddItem(event);
  api.setDebugLogging(true);
  observers.calendar.onError(calendar, 'TEST', 'debug-visible');
  if (consoleErrors === 0) throw new Error('provider errors not logged when debug logging enabled');

  const descriptionOnly = await api.getSnapshot(start, end, {
    ...options, truncateDescriptions: true, truncateLocations: false, useCache: false
  });
  if (descriptionOnly.calendars[0].events[0].description !== 'abcde…') throw new Error('independent description truncation failed');
  if (descriptionOnly.calendars[0].events[0].location !== 'Somewhere') throw new Error('location truncation should be independently disabled');

  const locationOnly = await api.getSnapshot(start, end, {
    ...options, truncateDescriptions: false, truncateLocations: true, useCache: false
  });
  if (locationOnly.calendars[0].events[0].description !== 'abcdefghijk') throw new Error('description truncation should be independently disabled');
  if (locationOnly.calendars[0].events[0].location !== 'Some…') throw new Error('independent location truncation failed');

  const newInstallDefaults = await api.getSnapshot('2026-11-23T00:00:00.000Z', '2026-11-25T00:00:00.000Z', {
    includeDescriptions: true, includeLocations: true,
    maxDescriptionChars: 6, maxLocationChars: 5, useCache: false
  });
  if (newInstallDefaults.calendars[0].events[0].description !== 'abcde…') throw new Error('description truncation should default to enabled');
  if (newInstallDefaults.calendars[0].events[0].location !== 'Somewhere') throw new Error('location truncation should default to disabled');

  // Restore the event's test range before exercising live notifications.
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });

  // Item observers produce direct serialized changes without requesting a full snapshot.
  const directChanges = [];
  let fallbackRefreshes = 0;
  api.onChanged.addListener(() => { fallbackRefreshes++; });
  api.onItemChanges.addListener(changes => directChanges.push(changes));

  // A provider error is a diagnostic, not a calendar change: it must neither
  // request a refresh nor invalidate the cached read of that calendar.
  readFailure = false;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });
  const readsBeforeProviderError = calendarReadCounts.get('calendar-1') || 0;
  const refreshesBeforeProviderError = fallbackRefreshes;
  observers.calendar.onError(calendar, 'TEST', 'offline');
  if (fallbackRefreshes !== refreshesBeforeProviderError) {
    throw new Error('a provider error requested a refresh');
  }
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false });
  if ((calendarReadCounts.get('calendar-1') || 0) !== readsBeforeProviderError) {
    throw new Error('a provider error invalidated the cached calendar');
  }
  if (directChanges.length !== 0) throw new Error('a provider error produced direct changes');

  observers.calendar.onAddItem(event);
  if (directChanges.length !== 1 || directChanges[0][0].operation !== 'add') {
    throw new Error('onAddItem did not emit a direct add change');
  }
  const oldEvent = {
    ...event,
    title: 'Old title',
    startDate: dt('2026-11-20T10:00:00Z'),
    endDate: dt('2026-11-20T11:00:00Z'),
    calendar
  };
  event.title = 'Updated title';
  observers.calendar.onModifyItem(event, oldEvent);
  if (directChanges[1]?.[0]?.operation !== 'modify'
      || directChanges[1][0].event.title !== 'Updated title') {
    throw new Error('onModifyItem did not emit a direct modify change');
  }
  const movedOldEvent = {
    ...event,
    startDate: dt('2026-11-20T10:00:00Z'),
    endDate: dt('2026-11-20T11:00:00Z'),
    calendar
  };
  const movedNewEvent = {
    ...event,
    startDate: dt('2026-11-21T10:00:00Z'),
    endDate: dt('2026-11-21T11:00:00Z'),
    calendar
  };
  observers.calendar.onModifyItem(movedNewEvent, movedOldEvent);
  if (directChanges[2]?.[0]?.operation !== 'modify'
      || directChanges[2][0].event.start !== '2026-11-21T10:00:00.000Z') {
    throw new Error('date move was not forwarded as a direct modification with the new start date');
  }
  observers.calendar.onDeleteItem(event);
  if (directChanges[3]?.[0]?.operation !== 'remove') {
    throw new Error('onDeleteItem did not emit a direct remove change');
  }

  // A recurrence exception is already one concrete occurrence; direct observer
  // serialization must still exclude it when it lies outside the exported range.
  const outsideOccurrence = {
    ...event,
    id: 'evt-recurring',
    recurrenceId: { icalString: '20261220T100000Z' },
    startDate: dt('2026-12-20T10:00:00Z'),
    endDate: dt('2026-12-20T11:00:00Z'),
    calendar
  };
  const changesBeforeOutsideOccurrence = directChanges.length;
  observers.calendar.onAddItem(outsideOccurrence);
  if (directChanges.length !== changesBeforeOutsideOccurrence) {
    throw new Error('out-of-range recurrence occurrence leaked into direct changes');
  }
  const inRangeOccurrence = {
    ...event,
    id: 'evt-recurring',
    recurrenceId: { icalString: '20261120T100000Z' },
    startDate: dt('2026-11-20T10:00:00Z'),
    endDate: dt('2026-11-20T11:00:00Z'),
    calendar
  };
  observers.calendar.onAddItem(inRangeOccurrence);
  if (directChanges.length !== changesBeforeOutsideOccurrence + 1
      || directChanges.at(-1)?.[0]?.event?.uid !== 'calendar-1:evt-recurring:20261120T100000Z') {
    throw new Error('in-range recurrence occurrence was not represented as one direct item change');
  }
  const recurringMaster = {
    ...event,
    id: 'evt-series',
    recurrenceInfo: {
      getOccurrences() { return [inRangeOccurrence]; }
    },
    calendar
  };
  observers.calendar.onAddItem(recurringMaster);
  if (directChanges.at(-1)?.[0]?.event?.uid !== 'calendar-1:evt-recurring:20261120T100000Z') {
    throw new Error('recurring master was not expanded into its in-range occurrence');
  }

  // Batch notifications are coalesced into one direct extension event, not a full refresh.
  directChanges.length = 0;
  observers.calendar.onStartBatch(calendar);
  observers.calendar.onAddItem(event);
  observers.calendar.onModifyItem(event, oldEvent);
  observers.calendar.onDeleteItem(event);
  observers.calendar.onEndBatch(calendar);
  if (directChanges.length !== 1 || directChanges[0].length !== 3) {
    throw new Error(`batch emitted ${directChanges.length} direct notifications containing ${directChanges[0]?.length || 0} changes`);
  }
  if (fallbackRefreshes !== 0) throw new Error('ordinary item changes unexpectedly requested a full calendar refresh');

  // Each calendar's batch holds back only that calendar.
  {
    const slow = makeCalendar('batch-slow');
    const other = makeCalendar('batch-other');
    const itemOf = (target, id) => Object.assign(Object.create(event), { id, calendar: target });
    const delivered = () => directChanges.splice(0).map(
      changes => changes.map(value => `${value.operation} ${value.calendarId} ${value.event.uid.split(':')[1]}`).join(', '));
    const expect = (actual, expected, what) => {
      if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        throw new Error(`${what}: expected ${JSON.stringify(expected)}, saw ${JSON.stringify(actual)}`);
      }
    };
    directChanges.length = 0;
    let refreshes = fallbackRefreshes;

    observers.calendar.onStartBatch(slow);
    observers.calendar.onAddItem(itemOf(slow, 'held'));
    observers.calendar.onAddItem(itemOf(other, 'free'));
    expect(delivered(), ['add batch-other free'], 'a change of a calendar that is not in a batch');
    observers.calendar.onPropertyChanged(other, 'name', 'renamed', 'old');
    expect(fallbackRefreshes - refreshes, 1, 'a property change of a calendar that is not in a batch');
    refreshes = fallbackRefreshes;

    // A second batch that ends first delivers its own changes.
    observers.calendar.onStartBatch(other);
    observers.calendar.onAddItem(itemOf(other, 'batched'));
    observers.calendar.onEndBatch(other);
    expect(delivered(), ['add batch-other batched'], 'the batch that ended first');

    // A move between calendars is split between them.
    observers.calendar.onModifyItem(itemOf(other, 'moved'), itemOf(slow, 'moved'));
    expect(delivered(), ['add batch-other moved'], 'the side of a move that is not in a batch');

    observers.calendar.onEndBatch(slow);
    expect(delivered(), ['add batch-slow held, remove batch-slow moved'], 'what the slow batch held');
    expect(fallbackRefreshes - refreshes, 0, 'refreshes for ordinary batched changes');

    // Overflowing one batch leaves the other calendar's changes alone.
    observers.calendar.onStartBatch(slow);
    observers.calendar.onStartBatch(other);
    observers.calendar.onAddItem(itemOf(other, 'kept'));
    const many = {
      ...event, id: 'too-many', calendar: slow,
      recurrenceInfo: { getOccurrences: (_start, _end, maxCount) => Array.from({ length: maxCount }, (_, index) => ({
        ...itemOf(slow, 'too-many'), recurrenceId: { icalString: `r${index}` } })) }
    };
    observers.calendar.onAddItem(many);
    observers.calendar.onEndBatch(other);
    expect(delivered(), ['add batch-other kept'], 'the batch beside an overflowing one');
    expect(fallbackRefreshes - refreshes, 0, 'refreshes before the overflowing batch ends');
    observers.calendar.onEndBatch(slow);
    expect(delivered(), [], 'an overflowed batch sends no changes');
    expect(fallbackRefreshes - refreshes, 1, 'an overflowed batch asks for one snapshot');

    // Reloading an .ics calendar is reported as a batch that adds the current
    // items, then onLoad. Nothing reports the items that are gone, so only a
    // snapshot can remove them: that onLoad is not redundant.
    const feed = makeCalendar('batch-feed');
    for (const [what, ids] of [['a reload', ['current']], ['a reload of an emptied calendar', []]]) {
      refreshes = fallbackRefreshes;
      observers.calendar.onStartBatch(feed);
      ids.forEach(id => observers.calendar.onAddItem(itemOf(feed, id)));
      observers.calendar.onEndBatch(feed);
      observers.calendar.onLoad(feed);
      expect(fallbackRefreshes - refreshes, 1, what);
    }
    // The same when an item changed shortly before the reload.
    observers.calendar.onModifyItem(itemOf(feed, 'current'), itemOf(feed, 'current'));
    observers.calendar.onAddItem(itemOf(feed, 'edited'));
    refreshes = fallbackRefreshes;
    observers.calendar.onStartBatch(feed);
    observers.calendar.onEndBatch(feed);
    observers.calendar.onLoad(feed);
    expect(fallbackRefreshes - refreshes, 1, 'a reload just after a direct change');
    // An onLoad that only echoes a direct change is still ignored.
    observers.calendar.onAddItem(itemOf(feed, 'single'));
    refreshes = fallbackRefreshes;
    observers.calendar.onLoad(feed);
    expect(fallbackRefreshes - refreshes, 0, 'an onLoad following a single change');
    directChanges.length = 0;

    // Task settings apply to observed changes, so a change of state moves a
    // task in or out of the export.
    const todo = (id, extra) => ({
      ...itemOf(other, id), isTodo: true, entryDate: event.startDate, dueDate: event.endDate,
      isCompleted: false, ...extra
    });
    const taskOptions = { includeDescriptions: true, includeLocations: true, useCache: false };
    const observed = async (settings, act) => {
      await api.getSnapshot(start, end, { ...taskOptions, ...settings });
      directChanges.length = 0;
      act();
      return directChanges.splice(0).flat().map(value =>
        `${value.operation} ${value.event.uid.split(':')[1]} ${value.event.completed}/${value.event.undated}`);
    };
    const open = todo('t');
    const done = todo('t', { isCompleted: true });
    const undated = todo('u', { entryDate: null, dueDate: null, creationDate: event.startDate });
    const all = () => {
      observers.calendar.onAddItem(open);
      observers.calendar.onModifyItem(done, open);
      observers.calendar.onModifyItem(open, done);
      observers.calendar.onAddItem(undated);
    };
    expect(await observed({}, all),
      ['add t false/false', 'remove t false/false', 'add t false/false', 'add u false/true'], 'the default task settings');
    expect(await observed({ includeCompletedTasks: true }, all),
      ['add t false/false', 'modify t true/false', 'modify t false/false', 'add u false/true'], 'with completed tasks');
    expect(await observed({ includeUndatedTasks: false }, () => observers.calendar.onAddItem(undated)),
      [], 'without undated tasks');
    expect(await observed({ includeTasks: false }, all), [], 'without tasks');

    // Cancelled items and declined invitations, and observed changes to them.
    const scheduling = Object.assign(Object.create(context.Ci.calISchedulingSupport.prototype), other, {
      isInvitation: item => item.reply !== undefined,
      getInvitedAttendee: item => ({ participationStatus: item.reply })
    });
    const meeting = (id, extra) => Object.assign(itemOf(other, id), extra);
    const invited = (id, reply) => meeting(id, { calendar: scheduling, reply });
    const plain = meeting('p');
    const cancelled = meeting('p', { status: 'CANCELLED' });
    const accepted = invited('m', 'ACCEPTED');
    const declined = invited('m', 'DECLINED');
    const flags = async (settings, act) => {
      await api.getSnapshot(start, end, { ...taskOptions, ...settings });
      directChanges.length = 0;
      act();
      return directChanges.splice(0).flat().map(value => [value.operation, value.event.uid.split(':')[1],
        value.event.cancelled ? 'cancelled' : '', value.event.declined ? 'declined' : ''].filter(Boolean).join(' '));
    };
    const changes = () => {
      observers.calendar.onModifyItem(cancelled, plain);
      observers.calendar.onModifyItem(plain, cancelled);
      observers.calendar.onModifyItem(declined, accepted);
      observers.calendar.onModifyItem(accepted, declined);
      observers.calendar.onAddItem(todo('t', { status: 'CANCELLED' }));
    };
    expect(await flags({}, changes), ['remove p', 'add p', 'remove m', 'add m'],
      'hidden by default, and back once reinstated or accepted');
    expect(await flags({ hideCancelled: false }, changes),
      ['modify p cancelled', 'modify p', 'remove m', 'add m', 'add t cancelled'], 'showing cancelled items');
    expect(await flags({ hideDeclined: false }, changes),
      ['remove p', 'add p', 'modify m declined', 'modify m'], 'showing declined meetings');
    // A calendar without scheduling support has no replies to go by.
    expect(await flags({}, () => observers.calendar.onAddItem(meeting('q', { reply: 'DECLINED' }))),
      ['add q'], 'a calendar that cannot tell');

    // A meeting the user organized: Thunderbird records the reply on the
    // organizer, or some services on the organizer's attendee entry.
    const mine = Object.assign(Object.create(scheduling), {
      isInvitation: () => false,
      getProperty: name => name === 'organizerId' ? 'mailto:Me@example.com' : other.getProperty(name)
    });
    const organized = (id, organizer, attendees = []) =>
      meeting(id, { calendar: mine, organizer, getAttendees: () => attendees });
    const me = status => ({ id: 'mailto:me@example.com', participationStatus: status });
    const someone = status => ({ id: 'mailto:them@example.com', participationStatus: status });
    expect(await flags({}, () => {
      observers.calendar.onAddItem(organized('declined-by-me', me('DECLINED')));
      observers.calendar.onAddItem(organized('declined-as-attendee', me(undefined), [me('DECLINED')]));
      observers.calendar.onAddItem(organized('going', me('ACCEPTED'), [someone('DECLINED')]));
      observers.calendar.onAddItem(organized('theirs', someone('DECLINED')));
    }), ['add going', 'add theirs'], "one's own reply counts, not that of others");

    // Leave the counters as the checks below expect them.
    fallbackRefreshes = 0;
  }

  const largeRecurrenceMaxCounts = [];
  function largeRecurringMaster(id, count) {
    return {
      ...event,
      id,
      recurrenceInfo: {
        getOccurrences(_rangeStart, _rangeEnd, maxCount) {
          // Mirror Thunderbird's maxCount contract and record the requested
          // cap so the regression test can prove the expansion is bounded.
          largeRecurrenceMaxCounts.push(maxCount);
          return Array.from({ length: Math.min(count, maxCount) }, (_, index) => ({
            ...event,
            id,
            recurrenceId: { icalString: `20261120T${String(index % 24).padStart(2, '0')}0000Z-${index}` },
            startDate: dt('2026-11-20T10:00:00Z'),
            endDate: dt('2026-11-20T11:00:00Z'),
            calendar
          }));
        }
      },
      calendar
    };
  }

  // A single recurring-series edit must be size-checked before forwarding its
  // expanded occurrence list to the background script.
  directChanges.length = 0;
  let refreshesBeforeLargeDirectChange = fallbackRefreshes;
  observers.calendar.onAddItem(largeRecurringMaster('large-direct-series', 5001));
  if (directChanges.length !== 0 || fallbackRefreshes !== refreshesBeforeLargeDirectChange + 1) {
    throw new Error('oversized direct recurrence change was not replaced with one full-snapshot refresh');
  }
  if (largeRecurrenceMaxCounts.at(-1) !== 5001) {
    throw new Error(`recurrence expansion was not bounded to the 5,001-item sentinel: ${largeRecurrenceMaxCounts.at(-1)}`);
  }

  // A series modification must count both old and new expansions before
  // allocating its keyed diff maps. Each side is below the per-series cap,
  // but their combined six thousand occurrences exceed the direct budget.
  directChanges.length = 0;
  refreshesBeforeLargeDirectChange = fallbackRefreshes;
  observers.calendar.onModifyItem(
    largeRecurringMaster('large-modified-series', 3000),
    largeRecurringMaster('large-modified-series', 3000)
  );
  if (directChanges.length !== 0 || fallbackRefreshes !== refreshesBeforeLargeDirectChange + 1) {
    throw new Error('oversized old-plus-new recurrence modification did not fall back to a full snapshot');
  }

  // A batch's cumulative size must be checked before appending the second
  // recurrence expansion. This exercises the overflow branch without relying
  // on the JavaScript engine's maximum function-argument count.
  directChanges.length = 0;
  refreshesBeforeLargeDirectChange = fallbackRefreshes;
  observers.calendar.onStartBatch(calendar);
  observers.calendar.onAddItem(largeRecurringMaster('large-batch-series-a', 3000));
  observers.calendar.onAddItem(largeRecurringMaster('large-batch-series-b', 3000));
  const expansionsAtOverflow = largeRecurrenceMaxCounts.length;
  observers.calendar.onAddItem(largeRecurringMaster('large-batch-series-c', 3000));
  if (largeRecurrenceMaxCounts.length !== expansionsAtOverflow) {
    throw new Error('provider batch continued expanding recurrence items after its safety limit was exceeded');
  }
  observers.calendar.onEndBatch(calendar);
  if (directChanges.length !== 0 || fallbackRefreshes !== refreshesBeforeLargeDirectChange + 1) {
    throw new Error('oversized cumulative batch did not fall back to one full-snapshot refresh');
  }

  // Moving an event between calendars invalidates both cached calendar entries.
  // The next cached snapshot must reread both providers and reflect the move.
  const secondCalendar = makeCalendar('calendar-2');
  const crossCalendarOld = { ...event, id: 'cross-calendar-move', title: 'Before move', calendar };
  const crossCalendarNew = { ...crossCalendarOld, title: 'After move', calendar: secondCalendar };
  calendarItems.set('calendar-1', [event, crossCalendarOld]);
  calendarItems.set('calendar-2', []);
  manager.getCalendars = () => [calendar, secondCalendar];
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });
  const sourceReadsBeforeMove = calendarReadCounts.get('calendar-1') || 0;
  const destinationReadsBeforeMove = calendarReadCounts.get('calendar-2') || 0;
  directChanges.length = 0;
  observers.calendar.onModifyItem(crossCalendarNew, crossCalendarOld);
  const crossCalendarChanges = directChanges.at(-1) || [];
  if (crossCalendarChanges.length !== 2
      || crossCalendarChanges[0].operation !== 'remove'
      || crossCalendarChanges[0].calendarId !== 'calendar-1'
      || crossCalendarChanges[1].operation !== 'add'
      || crossCalendarChanges[1].calendarId !== 'calendar-2') {
    throw new Error('cross-calendar move was not represented as removal from the source and addition to the destination');
  }
  calendarItems.set('calendar-1', [event]);
  calendarItems.set('calendar-2', [crossCalendarNew]);
  const afterCrossCalendarMove = await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if ((calendarReadCounts.get('calendar-1') || 0) !== sourceReadsBeforeMove + 1
      || (calendarReadCounts.get('calendar-2') || 0) !== destinationReadsBeforeMove + 1) {
    throw new Error('cross-calendar move did not invalidate both source and destination calendar caches');
  }
  const sourceEntry = afterCrossCalendarMove.calendars.find(entry => entry.id === 'calendar-1');
  const destinationEntry = afterCrossCalendarMove.calendars.find(entry => entry.id === 'calendar-2');
  if (sourceEntry.events.some(value => value.uid.includes('cross-calendar-move'))
      || !destinationEntry.events.some(value => value.uid.includes('cross-calendar-move'))) {
    throw new Error('cross-calendar move was not reflected in the next full snapshot');
  }
  calendarItems.delete('calendar-1');
  calendarItems.delete('calendar-2');
  manager.getCalendars = () => [calendar];
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });

  // A snapshot requested while a provider is already inside a batch must defer
  // the provider query, retain last-good data, and request a refresh on batch end.
  let refreshesBeforeBatch = fallbackRefreshes;
  const readsBeforeActiveBatch = calendarReadCounts.get('calendar-1') || 0;
  observers.calendar.onStartBatch(calendar);
  const duringActiveBatch = await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if (duringActiveBatch.calendars[0].status !== 'stale'
      || duringActiveBatch.calendars[0].events.length !== 1) {
    throw new Error('snapshot during active batch did not preserve the last-known-good events as stale');
  }
  if ((calendarReadCounts.get('calendar-1') || 0) !== readsBeforeActiveBatch) {
    throw new Error('snapshot queried a provider while its batch was active');
  }
  observers.calendar.onEndBatch(calendar);
  if (fallbackRefreshes <= refreshesBeforeBatch) {
    throw new Error('batch completion did not request a follow-up snapshot after an active-batch deferral');
  }
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });

  // A snapshot already reading from a provider must be invalidated if a batch
  // starts before the read completes. This prevents caching a partial batch.
  let releaseRead;
  let markReadStarted;
  const readStarted = new Promise(resolve => { markReadStarted = resolve; });
  const readGate = {
    promise: new Promise(resolve => { releaseRead = resolve; }),
    signalStarted: markReadStarted
  };
  calendarReadGates.set('calendar-1', readGate);
  const overlappingSnapshotPromise = api.getSnapshot(start, end, {
    ...options, enableDebugLogs: false, useCache: false
  });
  await readStarted;
  observers.calendar.onStartBatch(calendar);
  releaseRead();
  const overlappingSnapshot = await overlappingSnapshotPromise;
  if (overlappingSnapshot.calendars[0].status !== 'stale'
      || overlappingSnapshot.calendars[0].events.length !== 1) {
    throw new Error('snapshot overlapping a provider batch was incorrectly accepted as fresh');
  }
  calendarReadGates.delete('calendar-1');
  refreshesBeforeBatch = fallbackRefreshes;
  observers.calendar.onEndBatch(calendar);
  if (fallbackRefreshes <= refreshesBeforeBatch) {
    throw new Error('ending a batch overlapping a provider read did not schedule a repair refresh');
  }
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });

  // A change that overtakes a read is not a sync failure. The read completed, so
  // its events are exported as ordinary data, the calendar is not marked stale
  // (that would hide it for users who do not show stale events), and the result
  // is not cached so that the next refresh reads the calendar again.
  const freshCalendar = makeCalendar('fresh', 10);
  manager.getCalendars = () => [freshCalendar];
  let releaseFresh;
  let markFreshStarted;
  const freshStarted = new Promise(resolve => { markFreshStarted = resolve; });
  calendarReadGates.set('fresh', {
    promise: new Promise(resolve => { releaseFresh = resolve; }),
    signalStarted: markFreshStarted
  });
  const freshSnapshotPromise = api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });
  await freshStarted;
  observers.calendar.onLoad(freshCalendar);
  releaseFresh();
  const freshSnapshot = await freshSnapshotPromise;
  calendarReadGates.delete('fresh');
  const freshEntry = freshSnapshot.calendars[0];
  if (freshEntry.stale || freshEntry.status !== 'ok' || freshEntry.error) {
    throw new Error('a read overtaken by an ordinary change must not be marked stale');
  }
  if (freshEntry.events.length !== 1) {
    throw new Error('a completed read overtaken by a change exported no events although it had read one');
  }
  const readsBeforeRepeat = calendarReadCounts.get('fresh') || 0;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if ((calendarReadCounts.get('fresh') || 0) !== readsBeforeRepeat + 1) {
    throw new Error('a read overtaken by a change must not be cached');
  }

  // A provider batch that begins during a read with nothing cached still makes
  // the calendar stale: the read may be a partial state of the sync.
  const batchedCalendar = makeCalendar('batched', 10);
  manager.getCalendars = () => [batchedCalendar];
  let releaseBatched;
  let markBatchedStarted;
  const batchedStarted = new Promise(resolve => { markBatchedStarted = resolve; });
  calendarReadGates.set('batched', {
    promise: new Promise(resolve => { releaseBatched = resolve; }),
    signalStarted: markBatchedStarted
  });
  const batchedSnapshotPromise = api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });
  await batchedStarted;
  observers.calendar.onStartBatch(batchedCalendar);
  releaseBatched();
  const batchedEntry = (await batchedSnapshotPromise).calendars[0];
  calendarReadGates.delete('batched');
  observers.calendar.onEndBatch(batchedCalendar);
  if (batchedEntry.stale !== true || batchedEntry.status === 'ok' || batchedEntry.retryable !== false) {
    throw new Error('a read overlapping a provider batch must be reported as stale and not retryable');
  }

  // A provider batch that starts AND ends while a read is running leaves no
  // trace once it has closed, yet the read may mix states from before and after
  // the sync. A per-calendar batch generation makes the read stale anyway.
  async function readDuring(calendarObject, duringRead, extraOptions = {}) {
    const id = calendarObject.id;
    let release;
    let markStarted;
    const started = new Promise(resolve => { markStarted = resolve; });
    calendarReadGates.set(id, {
      promise: new Promise(resolve => { release = resolve; }),
      signalStarted: markStarted
    });
    const pending = api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false, ...extraOptions });
    await started;
    duringRead();
    release();
    const result = await pending;
    calendarReadGates.delete(id);
    return result.calendars[0];
  }
  const closedBatch = target => () => {
    observers.calendar.onStartBatch(target);
    observers.calendar.onEndBatch(target);
  };
  // With a previous result the entry carries its events and status "stale";
  // with nothing cached it is empty and its status is "error".
  const requireStaleNotRetryable = (entry, expectedEvents, what) => {
    const expectedStatus = expectedEvents > 0 ? 'stale' : 'error';
    if (entry.stale !== true || entry.status !== expectedStatus || entry.retryable !== false) {
      throw new Error(`${what}: expected a stale, non-retryable result, saw ${JSON.stringify({
        stale: entry.stale, status: entry.status, retryable: entry.retryable })}`);
    }
    if (entry.events.length !== expectedEvents) {
      throw new Error(`${what}: expected ${expectedEvents} events, saw ${entry.events.length}`);
    }
  };

  // (1) The batch closed before the read finished, with a previous result cached:
  //     the previous events are kept and a repair refresh was requested.
  const closedBatchCalendar = makeCalendar('gen-cached', 10);
  manager.getCalendars = () => [closedBatchCalendar];
  const primed = (await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false })).calendars[0];
  if (primed.status !== 'ok' || primed.events.length !== 1) throw new Error('could not prime the cache for the batch generation test');
  const refreshesBeforeClosedBatch = fallbackRefreshes;
  requireStaleNotRetryable(
    await readDuring(closedBatchCalendar, closedBatch(closedBatchCalendar)), 1,
    'a batch that started and ended during the read, previous result cached');
  if (fallbackRefreshes <= refreshesBeforeClosedBatch) {
    throw new Error('the end of a batch that overlapped a read did not request a repair refresh');
  }

  // (2) The same with nothing cached: stale and empty, for the host to preserve.
  const uncachedCalendar = makeCalendar('gen-empty', 10);
  manager.getCalendars = () => [uncachedCalendar];
  requireStaleNotRetryable(
    await readDuring(uncachedCalendar, closedBatch(uncachedCalendar)), 0,
    'a batch that started and ended during the read, nothing cached');

  // (3) A batch that cannot be attributed to a calendar affects every read.
  const globalBatchCalendar = makeCalendar('gen-global', 10);
  manager.getCalendars = () => [globalBatchCalendar];
  requireStaleNotRetryable(
    await readDuring(globalBatchCalendar, closedBatch(null)), 0,
    'an unattributed batch during the read');

  // (4) A batch of another calendar does not matter.
  const readCalendar = makeCalendar('gen-read', 10);
  const otherCalendar = makeCalendar('gen-other', 10);
  manager.getCalendars = () => [readCalendar];
  const unaffected = await readDuring(readCalendar, closedBatch(otherCalendar));
  if (unaffected.stale || unaffected.status !== 'ok' || unaffected.events.length !== 1) {
    throw new Error('a batch of another calendar must not affect the read');
  }
  const readsAfterOther = calendarReadCounts.get('gen-read') || 0;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if ((calendarReadCounts.get('gen-read') || 0) !== readsAfterOther) {
    throw new Error('a read unaffected by another calendar\'s batch must have been cached');
  }

  // (5) A batch that finished before the read began is part of the past.
  const finishedBeforeCalendar = makeCalendar('gen-before', 10);
  manager.getCalendars = () => [finishedBeforeCalendar];
  closedBatch(finishedBeforeCalendar)();
  const afterFinishedBatch = (await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false })).calendars[0];
  if (afterFinishedBatch.stale || afterFinishedBatch.status !== 'ok') {
    throw new Error('a batch that ended before the read began must not make the read stale');
  }
  const readsBeforeCachedRepeat = calendarReadCounts.get('gen-before') || 0;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if ((calendarReadCounts.get('gen-before') || 0) !== readsBeforeCachedRepeat) {
    throw new Error('a read that began after a batch ended must be cached');
  }

  // (6) Ordinary item and property changes during a read still give ordinary,
  //     uncached data: not stale and not retryable-flagged.
  const changedCalendar = makeCalendar('gen-item', 10);
  manager.getCalendars = () => [changedCalendar];
  const directChangesBefore = directChanges.length;
  const itemChange = () => {
    observers.calendar.onAddItem(Object.assign(Object.create(event), { calendar: changedCalendar }));
    observers.calendar.onPropertyChanged(changedCalendar, 'name', 'renamed', 'gen-item');
  };
  const overtaken = await readDuring(changedCalendar, itemChange);
  directChanges.length = directChangesBefore;
  if (overtaken.stale || overtaken.status !== 'ok' || overtaken.error || overtaken.events.length !== 1) {
    throw new Error('an ordinary change during the read must give a non-stale result');
  }
  const readsBeforeUncachedRepeat = calendarReadCounts.get('gen-item') || 0;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true });
  if ((calendarReadCounts.get('gen-item') || 0) !== readsBeforeUncachedRepeat + 1) {
    throw new Error('a read overtaken by an ordinary change must not be cached');
  }

  // Everything kept per calendar is forgotten when the calendar disappears, also
  // for calendars that only ever had a batch or a version bump and never a
  // cached read. The debug line reports how much is being tracked.
  const trackedCounts = async () => {
    consoleLines.length = 0;
    api.setDebugLogging(true);
    await api.getSnapshot(start, end, { ...options, enableDebugLogs: true });
    api.setDebugLogging(false);
    const line = consoleLines.find(text => text.includes('tracking '));
    if (!line) throw new Error('the timing line did not report what is being tracked');
    const match = /tracking (\d+) cached results, (\d+) versions, (\d+) batch counters/.exec(line);
    if (!match) throw new Error(`unexpected tracking report: ${line}`);
    return { cached: Number(match[1]), versions: Number(match[2]), batches: Number(match[3]) };
  };
  const keptCalendar = makeCalendar('prune-kept', 10);
  const goneCalendar = makeCalendar('prune-gone', 10);
  const neverCachedCalendar = makeCalendar('prune-never-cached', 10);
  manager.getCalendars = () => [keptCalendar, goneCalendar];
  closedBatch(keptCalendar)();
  closedBatch(goneCalendar)();
  closedBatch(neverCachedCalendar)();   // a batch counter and version for a calendar that is never read
  const beforePrune = await trackedCounts();
  if (beforePrune.cached !== 2) throw new Error(`expected 2 cached results, saw ${beforePrune.cached}`);
  if (beforePrune.versions !== 2 || beforePrune.batches !== 2) {
    throw new Error(`a calendar that is not listed must not be tracked: ${JSON.stringify(beforePrune)}`);
  }
  manager.getCalendars = () => [keptCalendar];
  const afterPrune = await trackedCounts();
  if (afterPrune.cached !== 1 || afterPrune.versions !== 1 || afterPrune.batches !== 1) {
    throw new Error(`a calendar that disappeared must be forgotten everywhere: ${JSON.stringify(afterPrune)}`);
  }
  manager.getCalendars = () => [];
  const afterAllGone = await trackedCounts();
  if (afterAllGone.cached !== 0 || afterAllGone.versions !== 0 || afterAllGone.batches !== 0) {
    throw new Error(`nothing may be tracked when no calendar exists: ${JSON.stringify(afterAllGone)}`);
  }
  // A calendar that returns under the same id starts afresh and reads normally.
  manager.getCalendars = () => [goneCalendar];
  const returned = (await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: true })).calendars[0];
  if (returned.stale || returned.status !== 'ok' || returned.events.length !== 1) {
    throw new Error('a calendar that returns after being forgotten must read normally');
  }

  // Five calendars are used to verify that at most three providers are active.
  manager.getCalendars = () => [
    makeCalendar('a', 25), makeCalendar('b', 25), makeCalendar('c', 25),
    makeCalendar('d', 25), makeCalendar('e', 25)
  ];
  maxActiveReads = 0;
  await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, useCache: false });
  if (maxActiveReads > 3) throw new Error(`calendar concurrency exceeded three: ${maxActiveReads}`);

  // A stuck provider must time out instead of leaving the snapshot pending.
  manager.getCalendars = () => [makeCalendar('stuck', 0)];
  failNever = true;
  const timeoutStarted = Date.now();
  const timedOut = await api.getSnapshot(start, end, { ...options, enableDebugLogs: false, queryTimeoutSeconds: 5, useCache: false });
  const timeoutElapsed = Date.now() - timeoutStarted;
  if (timedOut.calendars[0].status !== 'error') throw new Error('timed-out calendar did not report an error state');
  if (timeoutElapsed < 4900 || timeoutElapsed > 9000) throw new Error(`query timeout duration unexpected: ${timeoutElapsed} ms`);

  console.log('Experiment API mock tests passed: independent truncation, floating-time/DST serialization, last-good fallback, debug gating, direct add/modify/move/remove notifications, oversized recurrence fallback, cross-calendar cache invalidation, batch/snapshot race guards, batches that start and end during a read, pruning of per-calendar bookkeeping, batch coalescing, concurrency <= 3, query timeout.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
