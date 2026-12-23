"""The fixtures the web-platform-tests' accessibility API tests (core-aam's
aamtests and the like) take from the WebDriver harness, given by Sashfold:
`session` steers one browser that runs for the whole run with its
accessibility bridge open, `inline` turns markup into a page, and
`full_configuration` carries the timeout. The tests themselves, and the
suite's own AT-SPI wrapper and its fixtures, run as they are.

tools/wpt-aam.sh loads this plugin; it names the browser's commands file in
SASHFOLD_AAM_COMMANDS and the folder for pages in SASHFOLD_AAM_PAGES."""
import itertools
import os
import time
from pathlib import Path

import pytest

TIMEOUT_S = float(os.environ.get("SASHFOLD_AAM_TIMEOUT", "10"))


class Session:
    """What the tests use of a WebDriver session: the address it shows, set
    to navigate, and the capabilities the accessibility fixtures read."""

    def __init__(self, commands):
        self.commands = Path(commands)
        self.done = Path(str(commands) + ".done")
        self.sent = 0
        self._url = None
        self.capabilities = {"browserName": "sashfold", "platformName": "linux"}

    def _ran(self):
        try:
            return int(self.done.read_text().strip() or 0)
        except (OSError, ValueError):
            return 0

    def send(self, line):
        with self.commands.open("a") as out:
            out.write(line + "\n")
        self.sent += 1
        stop = time.time() + TIMEOUT_S
        while self._ran() < self.sent:
            if time.time() > stop:
                raise TimeoutError(f"the browser did not run: {line}")
            time.sleep(0.01)

    def execute_script(self, source):
        """Runs a script in the page (one line), as WebDriver's Execute
        Script does; what it returns is not given back."""
        self.send("page-script " + " ".join(source.splitlines()))

    @property
    def url(self):
        return self._url

    @url.setter
    def url(self, address):
        self._url = address
        self.send(f"open {address}")


@pytest.fixture(scope="session")
def _sashfold_session():
    return Session(os.environ["SASHFOLD_AAM_COMMANDS"])


@pytest.fixture
def session(_sashfold_session):
    return _sashfold_session


_pages = itertools.count(1)


@pytest.fixture
def inline():
    """Markup as a page of its own, as the harness's inline() makes it: an
    HTML document with a charset, every page at an address of its own."""
    folder = Path(os.environ["SASHFOLD_AAM_PAGES"])

    def make(source, doctype="html", **_):
        prefix = {"html": "<!doctype html>\n<meta charset=utf-8>\n", "html_quirks": "", "xhtml": ""}.get(doctype, "")
        page = folder / f"page-{next(_pages)}.html"
        page.write_text(prefix + source, encoding="utf-8")
        return page.resolve().as_uri()

    return make


@pytest.fixture
def full_configuration():
    return {"timeout": TIMEOUT_S * 2}
