import { expect, it } from 'vitest'
import { previewMapping } from './model-map-preview'

it('uses exact rules before patterns, follows captures and stops before a cycle', () => {
  const mapping = { '/^old-(.*)$/': 'new-$1', 'old-fast': 'coding', coding: 'old-fast' }
  expect(previewMapping('old-fast', { mapping })).toBe('coding')
  expect(previewMapping('old-mini', mapping)).toBe('new-mini')
  expect(previewMapping('unknown', mapping)).toBe('unknown')
  expect(() => previewMapping('x', { '/[/': 'x' })).toThrow()
})
