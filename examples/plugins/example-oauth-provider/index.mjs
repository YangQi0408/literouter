// Example public OAuth client. Credentials and all HTTP calls stay in the host.
export function encode(ctx) {
  return { path: '/chat/completions', body: { ...ctx.body, stream: ctx.stream } };
}

export function decode(ctx) {
  return ctx.body;
}

export function stream(ctx) {
  if (ctx.eof || ctx.data === '[DONE]') return null;
  return { chunk: JSON.parse(ctx.data) };
}
