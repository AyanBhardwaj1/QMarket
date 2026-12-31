// Fetch wrapper for the QMarket Desk API. Every failure becomes an ApiError with a
// message that can be shown to the user as is.

export class ApiError extends Error {
  constructor(status, code, message, field) {
    super(message);
    this.name = 'ApiError';
    this.status = status;
    this.code = code;
    this.field = field || null;
  }
}

const FRIENDLY = {
  0: 'Cannot reach the QMarket Desk server. Check that it is still running, then try again.',
  404: 'The server does not know this request.',
  413: 'The request is too large for the server.',
  500: 'The server hit an internal error while computing this.',
};

/**
 * Call the API. `body` is JSON-encoded. Resolves to the parsed JSON (or null for 204).
 * Pass `signal` to cancel; a cancelled call rejects with an AbortError.
 */
export async function api(path, { method = 'GET', body, signal } = {}) {
  const init = { method, headers: { Accept: 'application/json' }, signal, credentials: 'same-origin' };
  if (body !== undefined) {
    init.headers['Content-Type'] = 'application/json';
    init.body = JSON.stringify(body);
  }
  let res;
  try {
    res = await fetch(path, init);
  } catch (e) {
    if (e && e.name === 'AbortError') throw e;
    throw new ApiError(0, 'network', FRIENDLY[0]);
  }
  if (res.status === 204) return null;
  const text = await res.text().catch(() => '');
  let data = null;
  if (text) {
    try { data = JSON.parse(text); } catch { data = null; }
  }
  if (!res.ok) {
    const err = data && data.error;
    const msg = (err && typeof err.message === 'string' && err.message) ||
      FRIENDLY[res.status] || `The server answered with status ${res.status}.`;
    throw new ApiError(res.status, (err && err.code) || 'http_' + res.status, msg, err && err.field);
  }
  if (data === null && text) throw new ApiError(res.status, 'bad_json', 'The server sent a response that could not be read.');
  return data;
}

export const get = (path, opts) => api(path, { ...opts, method: 'GET' });
export const post = (path, body, opts) => api(path, { ...opts, method: 'POST', body });
export const put = (path, body, opts) => api(path, { ...opts, method: 'PUT', body });
export const del = (path, opts) => api(path, { ...opts, method: 'DELETE' });

export const isAbort = (e) => e && e.name === 'AbortError';

/** Human-readable message for any thrown value. */
export function errorMessage(e) {
  if (!e) return 'Something went wrong.';
  if (typeof e === 'string') return e;
  return e.message || 'Something went wrong.';
}
