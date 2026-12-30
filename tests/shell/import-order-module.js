let seen;
try { seen = later(); } catch (error) { seen = error.message; }
order.push("module ran, " + seen);
export const name = "module";
