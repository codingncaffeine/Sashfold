// Before any script of the page's own: nothing after the page's first script is there yet.
document.documentElement.dataset.runnerStart = "started:" + (document.getElementById("marker") ? "late" : "early");
