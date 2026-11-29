export function onRequest(body, ctx) {
  const mapped = ctx.options.mapping?.[body.model];
  if (typeof mapped !== 'string' || !mapped) return;
  ctx.state.requested = body.model;
  return { ...body, model: mapped };
}

function restoreModel(body, ctx) {
  const model = ctx.state.requested;
  if (!model) return;
  if (typeof body.model === 'string') return { ...body, model };
  if (typeof body.response?.model === 'string') return { ...body, response: { ...body.response, model } };
  if (typeof body.message?.model === 'string') return { ...body, message: { ...body.message, model } };
  if (typeof body.modelVersion === 'string') return { ...body, modelVersion: model };
}

export const onResponse = restoreModel;
export const onEvent = restoreModel;
