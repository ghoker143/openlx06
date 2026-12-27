"use strict";
// Enter sends, Shift+Enter begins a new line. Everything else works without scripts.
const box = document.querySelector(".ask textarea");
if (box) box.addEventListener("keydown", (e) => {
  if (e.key !== "Enter" || e.shiftKey || e.isComposing || e.keyCode === 229) return; // 229: the input method's own Enter
  e.preventDefault();
  if (box.value.trim()) box.form.requestSubmit();
});
