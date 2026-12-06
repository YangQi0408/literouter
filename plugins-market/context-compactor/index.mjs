// Counts the model turns in a conversation and, once the configured budget is
// crossed, collapses the older part into one digest message before the request
// leaves the gateway. That keeps a long session under an upstream's
// per-session turn limit without losing the thread of what happened.
//
// Deterministic on purpose. A plugin cannot call a model, so the replacement is
// an extractive digest of what was dropped, not a rewrite of it.
//
// Handles all four ingress shapes, because onRequest runs before the gateway
// adapts the body: OpenAI/Anthropic chat (`messages`), OpenAI Responses
// (`input`), and Gemini (`contents`).

const DEFAULTS = {
  max_turns: 40,
  keep_recent: 8,
  digest_chars: 160,
  digest_budget: 12000,
};

// onRequest has 250 ms and the body can be 4 MiB, so the digest walks a bounded
// window of the dropped region instead of every message in it.
const MAX_DIGEST_LINES = 400;

function settings(ctx) {
  const raw = (ctx && ctx.options) || {};
  const read = (key, fallback, min, max) => {
    const value = raw[key];
    if (typeof value !== 'number' || !Number.isFinite(value)) return fallback;
    return Math.min(max, Math.max(min, Math.floor(value)));
  };
  return {
    max_turns: read('max_turns', DEFAULTS.max_turns, 1, 100000),
    keep_recent: read('keep_recent', DEFAULTS.keep_recent, 0, 100000),
    digest_chars: read('digest_chars', DEFAULTS.digest_chars, 0, 4000),
    digest_budget: read('digest_budget', DEFAULTS.digest_budget, 0, 400000),
  };
}

function flatten(content) {
  if (typeof content === 'string') return content;
  if (!Array.isArray(content)) return '';
  const parts = [];
  for (const part of content) {
    if (typeof part === 'string') parts.push(part);
    else if (part && typeof part === 'object' && typeof part.text === 'string') parts.push(part.text);
  }
  return parts.join('\n');
}

function clip(text, limit) {
  if (typeof text !== 'string' || limit <= 0) return '';
  // Slice before normalising, so one huge message costs one bounded scan
  // rather than a regex over the whole body.
  const head = text.length > limit * 4 ? text.slice(0, limit * 4) : text;
  const clean = head.replace(/\s+/g, ' ').trim();
  return clean.length <= limit ? clean : clean.slice(0, limit) + '...';
}

function header(dropped, turns) {
  const messages = dropped === 1 ? 'message' : 'messages';
  const counted = turns === 1 ? 'model turn' : 'model turns';
  return '[literouter compacted ' + dropped + ' earlier ' + messages + ' (' + turns + ' ' + counted +
    ' in total) to stay under the session turn limit. Excerpts of the dropped part follow; ' +
    'ask for any detail that is missing.]';
}

function body(lines, dropped, turns) {
  const head = header(dropped, turns);
  return lines.length ? head + '\n\n' + lines.join('\n') : head;
}

function lines(entries, opts) {
  const start = Math.max(0, entries.length - MAX_DIGEST_LINES);
  const out = [];
  let budget = opts.digest_budget;
  for (let i = start; i < entries.length; i++) {
    const line = entries[i];
    if (!line || line.length + 1 > budget) continue;
    budget -= line.length + 1;
    out.push(line);
  }
  return out;
}

// The cut only ever removes a prefix, so the one way to strand a tool result is
// to cut inside the block that answers a kept assistant turn. Walking back over
// those answers is enough; the opposite mistake cannot happen with a prefix cut.
function chatPlan(messages, opts) {
  if (!Array.isArray(messages)) return null;
  let turns = 0;
  for (const m of messages) if (m && m.role === 'assistant') turns++;
  if (turns <= opts.max_turns) return null;
  let head = 0;
  while (head < messages.length) {
    const role = messages[head] && messages[head].role;
    if (role !== 'system' && role !== 'developer') break;
    head++;
  }
  let cut = messages.length - opts.keep_recent;
  if (cut <= head) return null;
  while (cut > head && messages[cut] && messages[cut].role === 'tool') cut--;
  if (cut <= head) return null;
  const dropped = messages.slice(head, cut);
  const entries = [];
  for (const m of dropped) {
    if (!m || typeof m !== 'object' || m.role === 'tool') continue;
    const text = clip(flatten(m.content), opts.digest_chars);
    const calls = Array.isArray(m.tool_calls) ? m.tool_calls.length : 0;
    const note = calls ? ' (+' + calls + (calls === 1 ? ' tool call)' : ' tool calls)') : '';
    if (!text && !note) continue;
    entries.push('- ' + (m.role || 'user') + ': ' + text + note);
  }
  const note = { role: 'user', content: body(lines(entries, opts), dropped.length, turns) };
  return { messages: messages.slice(0, head).concat([note], messages.slice(cut)) };
}

function responsesPlan(request, opts) {
  // With a stored response the history lives upstream and `input` is only the
  // new turn. Rewriting it would detach the request from its own chain.
  if (typeof request.previous_response_id === 'string' && request.previous_response_id) return null;
  const input = request.input;
  if (!Array.isArray(input)) return null;
  let turns = 0;
  for (const item of input) if (item && item.type === 'message' && item.role === 'assistant') turns++;
  if (turns <= opts.max_turns) return null;
  let cut = input.length - opts.keep_recent;
  if (cut <= 0) return null;
  while (cut > 0 && input[cut] && (input[cut].type === 'function_call_output' || input[cut].role === 'tool')) cut--;
  if (cut <= 0) return null;
  const dropped = input.slice(0, cut);
  const entries = [];
  for (const item of dropped) {
    if (!item || typeof item !== 'object') continue;
    if (item.type === 'function_call_output' || item.type === 'reasoning') continue;
    if (item.type === 'function_call') {
      const args = typeof item.arguments === 'string' ? item.arguments : '';
      entries.push('- tool call ' + (item.name || '?') + ': ' + clip(args, opts.digest_chars));
      continue;
    }
    const text = clip(flatten(item.content), opts.digest_chars);
    if (text) entries.push('- ' + (item.role || 'user') + ': ' + text);
  }
  const note = {
    type: 'message',
    role: 'user',
    content: [{ type: 'input_text', text: body(lines(entries, opts), dropped.length, turns) }],
  };
  return { input: [note].concat(input.slice(cut)) };
}

function geminiPlan(contents, opts) {
  if (!Array.isArray(contents)) return null;
  let turns = 0;
  for (const c of contents) if (c && c.role === 'model') turns++;
  if (turns <= opts.max_turns) return null;
  let cut = contents.length - opts.keep_recent;
  if (cut <= 0) return null;
  const answers = (c) => Array.isArray(c && c.parts) &&
    c.parts.some((p) => p && typeof p === 'object' && p.functionResponse);
  while (cut > 0 && answers(contents[cut])) cut--;
  if (cut <= 0) return null;
  const dropped = contents.slice(0, cut);
  const entries = [];
  for (const c of dropped) {
    if (!c || typeof c !== 'object' || !Array.isArray(c.parts)) continue;
    const parts = [];
    for (const p of c.parts) if (p && typeof p.text === 'string') parts.push(p.text);
    const text = clip(parts.join('\n'), opts.digest_chars);
    if (text) entries.push('- ' + (c.role === 'model' ? 'assistant' : 'user') + ': ' + text);
  }
  const note = { role: 'user', parts: [{ text: body(lines(entries, opts), dropped.length, turns) }] };
  return { contents: [note].concat(contents.slice(cut)) };
}

export function onRequest(request, ctx) {
  if (!request || typeof request !== 'object' || Array.isArray(request)) return;
  const opts = settings(ctx);
  const plan = chatPlan(request.messages, opts) ||
    responsesPlan(request, opts) ||
    geminiPlan(request.contents, opts);
  return plan ? { ...request, ...plan } : undefined;
}
