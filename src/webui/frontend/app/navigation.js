const menuToggle = document.getElementById('menu-toggle');
menuToggle.addEventListener('click', () => {
  menuToggle.setAttribute('aria-expanded', menuToggle.getAttribute('aria-expanded') !== 'true');
});
document.getElementById('command-link').addEventListener('click', () => {
  const panel = document.getElementById('command-area');
  panel.open = true;
  panel.querySelector('summary').focus({preventScroll:true});
  panel.scrollIntoView({block:'start'});
});
document.querySelectorAll('.tab').forEach(t => {
  t.addEventListener('click', () => {
    document.querySelectorAll('.tab').forEach(x => {
      x.classList.remove('active');
      x.removeAttribute('aria-current');
    });
    document.querySelectorAll('.panel').forEach(x => x.classList.remove('active'));
    t.classList.add('active');
    t.setAttribute('aria-current', 'page');
    document.getElementById('panel-' + t.dataset.cmd).classList.add('active');
    menuToggle.setAttribute('aria-expanded', 'false');
    const title = document.getElementById('page-title');
    title.textContent = t.textContent;
    document.title = title.textContent + ' · Mosaicraft';
    generateCommand();
    if (!restoringDraft) {
      if (menuToggle.offsetWidth) title.focus({preventScroll:true});
      window.scrollTo(0, 0);
    }
  });
});

function openTab(command) {
  const tab = Array.from(document.querySelectorAll('.tab')).find(item => item.dataset.cmd === command);
  if (!tab) return;
  tab.click();
}

document.addEventListener('click', event => {
  const shortcut = event.target.closest && event.target.closest('[data-open-tab], [data-open-help]');
  if (!shortcut) return;
  openTab(shortcut.dataset.openTab || 'help');
  if (shortcut.hasAttribute('data-start-preview')) interactivePreview.start();
  if (shortcut.dataset.openHelp) {
    const section = document.getElementById(shortcut.dataset.openHelp);
    if (section && section.tagName === 'DETAILS') section.open = true;
  }
});

document.addEventListener('click', event =>
{
  const btn = event.target.closest ? event.target.closest('[data-copy-text]') : null;
  if (!btn)
  {
    return;
  }
  const text = btn.getAttribute('data-copy-text') || '';
  copyTextFromButton(text, btn);
});
