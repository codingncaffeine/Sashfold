"""The web-platform-tests' manual accessibility tests (core-aam/manual,
wai-aria/manual, accname/manual and the other -aam suites), checked over
AT-SPI2. Each file states, step by step, what an accessibility test tool
adapter (an "ATTA") should find in each platform's API; this module reads
the ATK column of every step and checks it against the browser's tree, as
an ATTA would. One test per step: "<file>|<step title>".

A step after ones that change an attribute or send an event (focus) loads
the page again and replays them in it, as the suite's ATTAcomm.js does them;
its "event" assertions are checked against what AT-SPI2 heard from the
element after the last of them.

Loaded by tools/wpt-aam.sh, which gives the fixtures (sashfold_aam.py and the
suite's own fixtures_a11y_api.py) and names the checkout in
SASHFOLD_AAM_CHECKOUT."""
import itertools
import json
import os
import re
import time
from pathlib import Path

import pytest

CHECKOUT = Path(os.environ.get("SASHFOLD_AAM_CHECKOUT", "."))
SUITES = ("core-aam", "wai-aria", "accname", "html-aam", "svg-aam", "graphics-aam", "dpub-aam")
DATA = re.compile(r"new ATTAcomm\(\s*(\{.*?\})\s*\)\s*;?\s*</script>", re.S)


def _steps():
    found = []
    for suite in SUITES:
        for page in sorted((CHECKOUT / suite / "manual").glob("*.html")):
            match = DATA.search(page.read_text(encoding="utf-8", errors="replace"))
            if not match:
                continue
            try:
                data = json.loads(match.group(1))
            except ValueError:
                continue
            steps = data.get("steps", [])
            relative = page.relative_to(CHECKOUT).as_posix()
            for index, step in enumerate(steps):
                checks = (step.get("test") or {}).get("ATK") or []
                if step.get("type", "test") != "test" or not checks:
                    continue
                before = [s for s in steps[:index] if s.get("type") in ("attribute", "event")]
                # The changes since the last test step: what this step's
                # events come from.
                recent = 0
                for earlier in reversed(steps[:index]):
                    if earlier.get("type", "test") == "test":
                        break
                    recent += 1
                found.append(pytest.param(page, step.get("element", "test"), checks, (before, recent),
                                          id=f"{relative}|{step.get('title', '')}"))
    return found


def _script_for(step):
    """What ATTAcomm.js does for an attribute or event step, as a script."""
    target = f"document.getElementById({json.dumps(step.get('element', 'test'))})"
    if step.get("type") == "attribute":
        name, value = step.get("attribute", ""), step.get("value", "")
        if value == "none":
            return f"{target}.removeAttribute({json.dumps(name)})"
        if value == '""':
            value = ""
        elif value.startswith('"'):
            value = value.strip('"')
        return f"{target}.setAttribute({json.dumps(name)}, {json.dumps(value)})"
    event = step.get("event", "")
    if event == "focus":
        return f"{target}.focus()"
    if event == "select":
        return f"{target}.select()"
    return f"{target}.dispatchEvent(new Event({json.dumps(event)}))"


_loads = itertools.count(1)


def _ids(atspi, node):
    return atspi.Accessible.get_attributes(node).get("id", "[unknown id]")


def _actual(atspi, node, kind, what):
    """What the tree says for one assertion's subject."""
    A = atspi.Accessible
    if kind == "property":
        if what == "role":
            return "ROLE_" + A.get_role(node).value_name.removeprefix("ATSPI_ROLE_")
        if what == "states":
            return atspi.get_state_list_helper(node)
        if what == "objectAttributes":
            return A.get_attributes_as_array(node)
        if what == "name":
            return A.get_name(node)
        if what.lower() == "description":
            return A.get_description(node)
        if what == "interfaces":
            return list(A.get_interfaces(node))
        if what == "relations":
            return list(atspi.get_relations_dictionary_helper(node))
        if what == "textAttributes":
            text = A.get_text_iface(node)
            if text is None:
                return []
            attributes = dict(atspi.Text.get_default_attributes(text))
            attributes.update(atspi.Text.get_text_attributes(text, 0)[0])
            return [f"{k}:{v}" for k, v in attributes.items()]
    if kind == "relation":
        return atspi.get_relations_dictionary_helper(node).get(what.removeprefix("ATSPI_"), [])
    if kind == "result":
        if what.startswith("atk_value_"):
            value = A.get_value_iface(node)
            if value is None:
                raise AssertionError("no Value interface")
            return {"atk_value_get_minimum_value()": atspi.Value.get_minimum_value,
                    "atk_value_get_maximum_value()": atspi.Value.get_maximum_value,
                    "atk_value_get_current_value()": atspi.Value.get_current_value}[what](value)
        if what in ("atk_table_get_n_rows()", "atk_table_get_n_columns()"):
            table = A.get_table_iface(node)
            if table is None:
                raise AssertionError("no Table interface")
            return (atspi.Table.get_n_rows if "rows" in what else atspi.Table.get_n_columns)(table)
        if what == "atk_table_cell_get_position()":
            cell = A.get_table_cell(node)
            if cell is None:
                raise AssertionError("no TableCell interface")
            _, row, column = atspi.TableCell.get_position(cell)
            return [f"row={row}", f"column={column}"]
        if what == "atk_table_cell_get_row_column_span()":
            cell = A.get_table_cell(node)
            if cell is None:
                raise AssertionError("no TableCell interface")
            # (libatspi gives the four numbers, with no success flag)
            row, column, row_span, column_span = atspi.TableCell.get_row_column_span(cell)[-4:]
            return [f"row={row}", f"column={column}", f"row_span={row_span}", f"column_span={column_span}"]
        if what == "atk_selection_clear_selection()":
            selection = A.get_selection_iface(node)
            if selection is None:
                raise AssertionError("no Selection interface")
            return atspi.Selection.clear_selection(selection)
    raise NotImplementedError(f"{kind} {what}")


def _expected_list(text):
    # "[a, b]": the ids a relation reaches.
    return [part.strip() for part in text.strip("[]").split(",") if part.strip()]


def _compare(actual, comparator, expected):
    if isinstance(actual, bool):
        actual = "true" if actual else "false"
    if isinstance(actual, (int, float)) and not isinstance(actual, bool):
        number = float(expected)
        return {"is": actual == number, "isNot": actual != number,
                "isLTE": actual <= number, "isGTE": actual >= number,
                "isLT": actual < number, "isGT": actual > number}[comparator]
    if isinstance(actual, list):
        wanted = _expected_list(expected) if expected.startswith("[") else [expected]
        if comparator == "contains":
            return all(item in actual for item in wanted)
        if comparator == "doesNotContain":
            return not any(item in actual for item in wanted)
        if comparator == "is":
            return sorted(actual) == sorted(wanted)
        if comparator == "isNot":
            return sorted(actual) != sorted(wanted)
    else:
        if comparator == "is":
            return str(actual) == expected
        if comparator == "isNot":
            return str(actual) != expected
        if comparator == "contains":
            return expected in str(actual)
        if comparator == "doesNotContain":
            return expected not in str(actual)
    raise NotImplementedError(f"comparator {comparator} on {type(actual).__name__}")


@pytest.mark.parametrize("page,element,checks,before", _steps())
def test_step(atspi, session, page, element, checks, before):
    before, recent = before
    # Each run of a page at an address of its own, so that the tree read is
    # this load's.
    session.url = page.resolve().as_uri() + f"?load={next(_loads)}"
    heard = []
    if before:
        atspi.test_url = session.url
        atspi.document = atspi._poll_for(atspi._find_fully_loaded_tab, f"Timeout looking for url: {session.url}")
        for step in before[:len(before) - max(recent, 1)]:
            session.execute_script(_script_for(step))
        types = sorted({c[3] for c in checks if c[:3] == ["event", "type", "is"]})
        listener = None
        if types:
            from gi.repository import GLib
            listener = atspi.EventListener.new(lambda event: heard.append(event))
            for kind in types:
                listener.register(kind)
        for step in before[len(before) - max(recent, 1):]:
            session.execute_script(_script_for(step))
        if listener is not None:
            context = GLib.MainContext.default()
            stop = time.time() + 1.0
            while time.time() < stop:
                while context.iteration(False):
                    pass
                time.sleep(0.01)
            for kind in types:
                listener.deregister(kind)
    if atspi.test_url != session.url or not atspi.document:
        atspi.test_url = session.url
        atspi.document = atspi._poll_for(atspi._find_fully_loaded_tab, f"Timeout looking for url: {session.url}")
    node = atspi._find_node_by_id(atspi.document, element)
    failures = []
    events = [c for c in checks if c[0] == "event"]
    if events:
        # The events heard from the element: one must have the type and
        # the details the step names.
        wanted_type = next((c[3] for c in events if c[1] == "type"), None)
        wanted = {c[1]: c[3] for c in events if c[1] != "type"}
        mine = [e for e in heard if e.source is not None and _ids(atspi, e.source) == element]
        match = [e for e in mine if (wanted_type is None or e.type == wanted_type)
                 and all(str(getattr(e, key, "")) == value for key, value in wanted.items())]
        if not match:
            failures.append(f"{events}: heard {[(e.type, e.detail1, e.detail2) for e in mine]}")
    for check in checks:
        if check[0] == "event":
            continue
        kind, what, comparator, expected = (check + ["", "", "", ""])[:4]
        if kind == "property" and what == "role" and node is not None and comparator in ("is", "isNot"):
            # By the role's value: libatspi has renamed some (PUSH_BUTTON
            # is BUTTON now) while keeping the old names as aliases.
            wanted = getattr(atspi.Role, expected.removeprefix("ROLE_"), None)
            if wanted is not None:
                role = atspi.Accessible.get_role(node)
                if (role == wanted) != (comparator == "is"):
                    failures.append(f"{check}: got {role.value_name}")
                continue
        if kind == "property" and what == "accessible":
            actual = node is not None
            if (expected == "true") != actual:
                failures.append(f"{check}: the node is {'there' if actual else 'not there'}")
            continue
        if node is None:
            failures.append(f"{check}: no node with id {element!r}")
            continue
        try:
            actual = _actual(atspi, node, kind, what)
            ok = _compare(actual, comparator, expected)
        except AssertionError as error:
            failures.append(f"{check}: {error}")
            continue
        if not ok:
            failures.append(f"{check}: got {actual!r}")
    assert not failures, "; ".join(failures)
