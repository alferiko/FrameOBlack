const button = document.querySelector(".command button");
if (navigator.clipboard && window.isSecureContext) {
  button.hidden = false;
  const icon = button.innerHTML;
  const hint = button.title;
  let timer;
  button.addEventListener("click", async () => {
    const code = button.previousElementSibling;
    try {
      await navigator.clipboard.writeText(code.textContent);
      button.textContent = "✓";
      button.title = button.dataset.done;
      button.setAttribute("aria-label", button.dataset.done);
      clearTimeout(timer);
      timer = setTimeout(() => {
        button.innerHTML = icon;
        button.title = hint;
        button.setAttribute("aria-label", hint);
      }, 1600);
    } catch {
      const selection = window.getSelection();
      selection.selectAllChildren(code);
    }
  });
}
