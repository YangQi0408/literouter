import { describe, expect, it } from 'vitest'
import { pluginFormOptions, pluginLabel, readPluginOptions } from './plugin-options'

describe('plugin options', () => {
  it('lifts legacy model-map rules into the structured form without dropping settings', () => {
    const options = { fast: 'gpt-4o', '/^gpt-.+$/': 'backup', keep_upstream_name: true, other: 42 }
    expect(pluginFormOptions({ id: 'model-map', options })).toEqual({
      mapping: { fast: 'gpt-4o', '/^gpt-.+$/': 'backup' }, keep_upstream_name: true, other: 42,
    })
    expect(options.fast).toBe('gpt-4o')
  })

  it('leaves structured mappings and other plugins untouched', () => {
    const options = { mapping: { fast: 'gpt-4o' }, extra: 'keep' }
    expect(pluginFormOptions({ id: 'model-map', options })).toEqual(options)
    expect(pluginFormOptions({ id: 'other', options: { fast: 'gpt-4o' } })).toEqual({ fast: 'gpt-4o' })
  })

  it('requires an object in the JSON editor and localizes labels with a fallback', () => {
    for (const value of ['null', '[]', '42', '{broken']) expect(() => readPluginOptions(value)).toThrow()
    expect(readPluginOptions('{"active":true}')).toEqual({ active: true })
    expect(pluginLabel({ en: 'Title', zh: '标题' }, 'zh')).toBe('标题')
    expect(pluginLabel({ en: 'Title' }, 'zh')).toBe('Title')
  })
})
