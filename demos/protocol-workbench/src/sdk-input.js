export const byteLength = text => new TextEncoder().encode(text).length;

export function parseField(param, input) {
  const fail = reason => { throw new Error(param.name + ' ' + reason); };
  const value = input ?? '';
  switch (param.kind) {
    case 'integer':
    case 'enum': {
      if (!/^-?\d+$/.test(value)) fail(param.kind === 'enum' ? '请选择枚举值' : '请输入整数');
      const n = Number(value);
      if (!Number.isSafeInteger(n) || n < (param.minimum ?? -Infinity) || n > (param.maximum ?? Infinity))
        fail('超出允许范围');
      if (param.kind === 'enum' && !param.options?.some(o => o.value === n)) fail('不是已声明的枚举值');
      return n;
    }
    case 'decimal':
      if (!/^(0|[1-9]\d{0,19})$/.test(value) || BigInt(value) > 18446744073709551615n)
        fail('请输入 uint64 范围内的十进制整数');
      if ((param.minimum != null && BigInt(value) < BigInt(param.minimum)) ||
          (param.maximum != null && BigInt(value) > BigInt(param.maximum))) fail('超出允许范围');
      return value;
    case 'boolean':
      if (!['true','false'].includes(value)) fail('请选择布尔值');
      return value === 'true';
    case 'text':
    case 'hex': {
      if (param.kind === 'hex' && !/^(?:[0-9a-f]{2})*$/i.test(value)) fail('请输入成对的十六进制字符');
      if (param.kind === 'text' && value.includes('\0')) fail('包含 NUL 字符');
      const size = param.kind === 'hex' ? value.length / 2 : byteLength(value);
      if (param.maxBytes != null && size > param.maxBytes) fail('最多 ' + param.maxBytes + ' 字节');
      if (param.minBytes != null && size < param.minBytes) fail('至少 ' + param.minBytes + ' 字节');
      return value;
    }
    default: fail('需要专用 SDK 上下文');
  }
}

// The editor can be changed after an SDK form has staged its request.
export function validateExchange(params, apis) {
  if ('payloadHex' in params && (typeof params.payloadHex !== 'string' || !/^(?:[0-9a-f]{2})*$/i.test(params.payloadHex)))
    throw new Error('payloadHex 需要成对的十六进制字符');
  const spec = apis.get(params.api);
  if (!spec) return; // Explicit calls may target a newer Host catalog.
  const inputs = spec.parameters.filter(p => p.kind !== 'length');
  const args = params.args;
  if (!args || typeof args !== 'object' || Array.isArray(args) ||
      Object.keys(args).length !== inputs.length) throw new Error('args 字段须与 SDK 签名一致，长度字段自动计算');
  for (const p of inputs) {
    if (!Object.prototype.hasOwnProperty.call(args,p.name)) throw new Error('缺少 SDK 参数 ' + p.name);
    const value = parseField(p, String(args[p.name]));
    if (args[p.name] !== value) throw new Error(p.name + ' 的 JSON 类型与 SDK 声明不一致');
  }
}
