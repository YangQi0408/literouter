export function models(provider, ctx) {
  return ctx.options.models ?? provider.model_ids;
}

export function encode(ctx) {
  return {
    path: '/generate',
    body: { engine: ctx.upstream_model, messages: ctx.body.messages, streaming: ctx.stream },
  };
}

export function decode(ctx) {
  return {
    id: ctx.request_id, model: ctx.model, object: 'chat.completion', created: 0,
    choices: [{ index: 0, message: { role: 'assistant', content: ctx.body.answer }, finish_reason: 'stop' }],
  };
}

export function stream(ctx) {
  if (!ctx.eof && ctx.data === '[DONE]') return null;
  const choice = ctx.eof
    ? { index: 0, delta: {}, finish_reason: 'stop' }
    : { index: 0, delta: { content: ctx.data }, finish_reason: null };
  return { chunk: {
    id: ctx.request_id, model: ctx.model, object: 'chat.completion.chunk', created: 0, choices: [choice],
  } };
}
