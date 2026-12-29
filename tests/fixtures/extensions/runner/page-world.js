// Among the page's own scripts: the page's globals, and no extension API.
document.documentElement.dataset.runnerMain = typeof window.pageSecret + ":" + typeof chrome + ":" + typeof window.runnerOnly;
