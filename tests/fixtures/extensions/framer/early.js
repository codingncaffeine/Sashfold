// Before the frame's own first script: what that script leaves is not there yet.
document.documentElement.dataset.early = "saw " + document.documentElement.dataset.pageRan;
