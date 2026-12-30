const themeToggle = document.querySelector('.theme-toggle');
const themeColor = document.querySelector('meta[name="theme-color"]');
const page = document.documentElement;
const systemTheme = matchMedia('(prefers-color-scheme: dark)');

function updateThemeControl() {
  const dark = page.dataset.theme ? page.dataset.theme === 'dark' : systemTheme.matches;
  themeToggle.setAttribute('aria-pressed', String(dark));
  themeColor.content = getComputedStyle(page).backgroundColor;
}

themeToggle.addEventListener('click', () => {
  const theme = themeToggle.getAttribute('aria-pressed') === 'true' ? 'light' : 'dark';
  page.dataset.theme = theme;
  try {
    localStorage.setItem('shotline-theme', theme);
  } catch {
    // The selection still applies for this page visit.
  }
  updateThemeControl();
});

systemTheme.addEventListener('change', updateThemeControl);
updateThemeControl();
themeToggle.hidden = false;

const status = document.querySelector('#copy-status');

if (navigator.clipboard?.writeText) {
  for (const button of document.querySelectorAll('[data-copy]')) {
    const command = document.getElementById(button.dataset.copy);
    let reset;
    button.hidden = false;
    button.addEventListener('click', async () => {
      clearTimeout(reset);
      try {
        await navigator.clipboard.writeText(command.textContent);
        button.textContent = 'Copied';
        status.textContent = 'Command copied to clipboard.';
      } catch {
        const selection = window.getSelection();
        selection.selectAllChildren(command);
        command.closest('pre').focus();
        status.textContent = 'Command selected. Use your keyboard or context menu to copy it.';
      }
      reset = setTimeout(() => {
        button.textContent = 'Copy';
        status.textContent = '';
      }, 2500);
    });
  }
}
