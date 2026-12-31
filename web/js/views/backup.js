// Back up and restore the workspace (the Data page's last section). A backup is
// a .tar file the server writes; a restore is checked by the server, staged, and
// applied when the Desk next starts. See docs/DESK_API.md, "Backups".

import { get, post, del, errorMessage } from '../api.js';
import { h, replace, clear, card, button, icon, callout, status, confirmDialog, busy, toast, uid } from '../ui.js';
import * as F from '../fmt.js';
import { sectionHead } from './common.js';

// Requests are limited to 48 MiB and base64 adds a third.
const MAX_UPLOAD_MB = 36;

function summaryText(s) {
  if (!s) return 'a backup';
  const when = s.created_at ? `made ${F.dateTime(s.created_at)}` : 'of unknown date';
  return `a backup ${when}, ${F.plural(s.files || 0, 'file')} (${F.num((s.bytes || 0) / 1024, 0)} KB)`;
}

// Base64 of a File without building one huge intermediate string per byte.
function readBase64(file) {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => {
      const url = String(reader.result || '');
      const comma = url.indexOf(',');
      resolve(comma >= 0 ? url.slice(comma + 1) : '');
    };
    reader.onerror = () => reject(new Error('The file could not be read.'));
    reader.readAsDataURL(file);
  });
}

export function backupSection() {
  const el = h('section', { class: 'section', id: 'backup' });
  const stateHost = h('div', { 'aria-live': 'polite' });
  let dataDir = '';

  // ---- download
  const download = h('a', { class: 'btn btn-primary', href: '/api/backup', download: '' }, icon('download'), h('span', { text: 'Download a backup' }));
  const backupCard = card({
    title: 'Back up',
    sub: 'One .tar file with every portfolio, ledger, imported dataset and Arena session, and a SHA-256 checksum for each file. Any tar program can open it.',
    body: [
      h('div', { class: 'row' }, download),
      h('p', { class: 'fine mt-12', text: 'Safe while you work: each file in the backup is a complete version. From a terminal: qmarket_desk --backup FILE.' }),
    ],
  });

  // ---- restore
  const fileInput = h('input', { type: 'file', accept: '.tar,application/x-tar', class: 'visually-hidden', id: uid('backup') });
  const fileLabel = h('label', { class: 'btn', for: fileInput.id }, icon('upload'), h('span', { text: 'Choose a backup file' }));
  const resultHost = h('div', { 'aria-live': 'polite' });
  const restoreCard = card({
    title: 'Restore',
    sub: 'The file is checked in full before anything changes. Your workspace is replaced by the backup the next time the Desk starts, and the current one is kept in a folder inside it.',
    body: [h('div', { class: 'row' }, fileLabel, fileInput), resultHost],
  });

  async function upload(file) {
    clear(resultHost);
    if (!file) return;
    if (file.size > MAX_UPLOAD_MB * 1048576) {
      replace(resultHost, callout('warn', 'This backup is too large to restore here',
        h('p', { text: `${file.name} is ${F.num(file.size / 1048576, 1)} MB; backups up to ${MAX_UPLOAD_MB} MB can be restored from this page. Stop the Desk and start it from a terminal with qmarket_desk --restore FILE instead.` })));
      return;
    }
    const ok = await confirmDialog({
      title: 'Restore this backup?',
      message: `${file.name} will be checked now. If it is sound, it replaces your workspace the next time the Desk starts. Until then nothing changes, and you can cancel. Your current workspace is kept.`,
      confirmLabel: 'Check and restore',
    });
    if (!ok) return;
    replace(resultHost, h('p', { class: 'fine mt-12' }, status('neutral', `Checking ${file.name}…`)));
    try {
      const archive = await readBase64(file);
      await post('/api/backup/restore', { archive });
      clear(resultHost);
      toast('The backup is sound and ready. Restart the Desk to finish.', 'good');
      await refresh();
    } catch (e) {
      replace(resultHost, callout('bad', 'This file cannot be restored', h('p', { text: errorMessage(e) }),
        h('p', { class: 'fine', text: 'Nothing was changed.' })));
    }
  }
  fileInput.addEventListener('change', () => { const f = fileInput.files[0]; fileInput.value = ''; upload(f); });

  // ---- state: a staged restore, or one applied at this start
  async function refresh() {
    let st;
    try {
      st = await get('/api/backup/pending');
    } catch (e) {
      replace(stateHost, callout('bad', 'The backup status could not be loaded', h('p', { text: errorMessage(e) })));
      return;
    }
    clear(stateHost);
    if (st.restored) {
      const where = dataDir ? `${dataDir}/${st.restored.previous}` : st.restored.previous;
      stateHost.appendChild(callout('good', 'Restored when the Desk started',
        h('p', { text: `This workspace is ${summaryText(st.restored.backup)}.` }),
        h('p', null, 'The workspace it replaced is kept in ', h('code', { class: 'path-text', text: where }), '. The three most recent are kept.')));
    }
    if (st.pending) {
      const cancel = button('Cancel the restore', {
        onClick: (e) => busy(e.currentTarget, async () => {
          try {
            await del('/api/backup/pending');
            toast('The restore was cancelled. Your workspace is unchanged.', 'info');
          } catch (err) {
            toast(errorMessage(err), 'bad');
          }
          await refresh();
        }),
      });
      stateHost.appendChild(callout('warn', 'A restore is waiting for a restart',
        h('p', { text: `When the Desk next starts, your workspace is replaced by ${summaryText(st.pending)}. Stop the Desk (Ctrl+C in its window) and start it again to finish.` }),
        h('div', { class: 'row mt-8' }, cancel)));
    }
  }

  el.append(
    sectionHead('Back up and restore', 'Everything you keep in the Desk is in one workspace folder on this computer. A backup is that folder as one file.'),
    stateHost,
    h('div', { class: 'grid cols-2 mt-12' }, backupCard, restoreCard),
  );
  get('/api/health').then((hh) => { dataDir = hh.data_dir || ''; }).catch(() => {}).finally(refresh);
  return el;
}
