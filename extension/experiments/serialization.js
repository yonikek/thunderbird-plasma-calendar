/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Turning calendar items into the plain objects that are exported.
// Loaded by implementation.js, which passes in what comes from elsewhere.
this.createSerialization = ({ cal }) => {
  function pad2(value) {
    return String(value).padStart(2, "0");
  }

  function isFloatingDateTime(dateTime) {
    try {
      const timezone = dateTime && dateTime.timezone;
      return Boolean(timezone && (timezone.isFloating === true || timezone.tzid === "floating"));
    } catch (error) {
      return false;
    }
  }

  function serializeDateTime(dateTime) {
    if (!dateTime) {
      return null;
    }
    if (dateTime.isDate) {
      return {
        value: `${dateTime.year}-${pad2(dateTime.month + 1)}-${pad2(dateTime.day)}`,
        floating: false
      };
    }
    if (isFloatingDateTime(dateTime)) {
      // A floating iCalendar DATE-TIME is a wall-clock value, not an instant.
      // getInTimezone(UTC) does not convert it; dateTimeToJsDate() then
      // interprets its fields using JavaScript Date semantics and can attach
      // the wrong offset. Preserve the fields and explicitly mark the value
      // so Plasma parses it as local time instead of UTC.
      const milliseconds = Number(dateTime.millisecond) || 0;
      const fraction = milliseconds === 0 ? "" : `.${String(milliseconds).padStart(3, "0")}`;
      return {
        value: `${dateTime.year}-${pad2(dateTime.month + 1)}-${pad2(dateTime.day)}` +
          `T${pad2(dateTime.hour)}:${pad2(dateTime.minute)}:${pad2(dateTime.second)}${fraction}`,
        floating: true
      };
    }
    return {
      value: cal.dtz.dateTimeToJsDate(dateTime.getInTimezone(cal.dtz.UTC)).toISOString(),
      floating: false
    };
  }

  function calendarColour(calendar) {
    try {
      return calendar.getProperty("color") || "";
    } catch (error) {
      return "";
    }
  }

  function itemDateTimes(item, isTodo) {
    if (isTodo) {
      const start = item.entryDate || item.dueDate || item.creationDate;
      const end = item.dueDate || start;
      return { start, end };
    }
    return { start: item.startDate, end: item.endDate };
  }

  function recurrenceString(item) {
    try {
      if (item.recurrenceId) {
        return item.recurrenceId.icalString || "";
      }
    } catch (error) {
      // Some providers expose recurrence IDs through a different wrapper.
    }
    return "";
  }

  function itemFilter(options) {
    return Ci.calICalendar.ITEM_FILTER_TYPE_EVENT |
      (options.includeTasks ? Ci.calICalendar.ITEM_FILTER_TYPE_TODO : 0) |
      Ci.calICalendar.ITEM_FILTER_CLASS_OCCURRENCES |
      Ci.calICalendar.ITEM_FILTER_COMPLETED_ALL;
  }

  function truncate(text, maxChars, enabled) {
    const value = String(text ?? "");
    if (!enabled || value.length <= maxChars) {
      return value;
    }
    let cut = value.slice(0, Math.max(0, maxChars - 1));
    if (/[\uD800-\uDBFF]$/.test(cut)) {
      cut = cut.slice(0, -1);
    }
    return `${cut.trimEnd()}\u2026`;
  }

  function itemDescription(item, options) {
    let text = "";
    try {
      text = item.descriptionText;
    } catch (error) {
      // Older Thunderbird versions may not expose descriptionText.
    }
    if (typeof text !== "string") {
      try {
        text = item.getProperty("DESCRIPTION") || "";
      } catch (error) {
        text = "";
      }
    }
    return truncate(text, options.maxDescriptionChars, options.truncateDescriptions);
  }

  function itemLocation(item, options) {
    try {
      return truncate(
        item.getProperty("LOCATION") || "",
        options.maxLocationChars,
        options.truncateLocations
      );
    } catch (error) {
      return "";
    }
  }

  function serializeItem(item, calendarId, calendarColor, options, recurrence) {
    const isTodo = typeof item.isTodo === "function"
      ? item.isTodo()
      : Boolean(item.isTodo);
    // The native host is told these two about each task, so that it can apply
    // the settings to tasks it already has.
    let taskState = null;
    if (isTodo) {
      // Filtered here, not only by the query: observer changes come through
      // this function too, so completing a task removes it, and reopening it
      // adds it again.
      taskState = { completed: Boolean(item.isCompleted), undated: !item.entryDate && !item.dueDate };
      if (!options.includeTasks
          || (taskState.undated && !options.includeUndatedTasks)
          || (taskState.completed && !options.includeCompletedTasks)) {
        return null;
      }
    }
    const { start, end } = itemDateTimes(item, isTodo);
    if (!start || !end) {
      return null;
    }

    const description = options.includeDescriptions ? itemDescription(item, options) : "";
    const location = options.includeLocations ? itemLocation(item, options) : "";
    let itemColor = "";
    try {
      itemColor = item.getProperty("X-MOZ-COLOR") || "";
    } catch (error) {
      // Item-level colours are optional.
    }

    const serializedStart = serializeDateTime(start);
    const serializedEnd = serializeDateTime(end);
    if (!serializedStart || !serializedEnd) {
      return null;
    }

    return {
      uid: `${calendarId}:${item.id || "unknown"}:${recurrence}`,
      title: item.title || "(untitled)",
      description,
      location,
      start: serializedStart.value,
      end: serializedEnd.value,
      startFloating: serializedStart.floating,
      endFloating: serializedEnd.floating,
      allDay: Boolean(start.isDate),
      kind: isTodo ? "todo" : "event",
      color: itemColor || calendarColor,
      ...taskState
    };
  }

  return { calendarColour, itemDateTimes, recurrenceString, itemFilter, serializeItem };
};
