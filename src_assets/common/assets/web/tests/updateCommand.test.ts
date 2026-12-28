/**
 * @file src_assets/common/assets/web/tests/updateCommand.test.ts
 * @brief The dashboard names an installer and options that exist.
 */
import { existsSync, readFileSync } from 'node:fs'
import { join } from 'node:path'

import { describe, expect, it } from 'bun:test'

import { updateCommand } from '../updateCommand.ts'

const root = join(import.meta.dirname, '../../../../..')

describe('update command', () => {
  it('stays on stable releases unless a nightly was offered', () => {
    expect(updateCommand(false)).toEndWith('| bash -s -- --update')
    expect(updateCommand(true)).toEndWith('| bash -s -- --update --nightly')
  })

  it('matches the installer in this repository', () => {
    const [, path] = updateCommand(true).match(/Hermes\/main\/(\S+)/) ?? []
    expect(existsSync(join(root, path))).toBe(true)
    const installer = readFileSync(join(root, path), 'utf8')
    for (const option of updateCommand(true).match(/ --[a-z]+/g) ?? []) {
      expect(installer).toMatch(new RegExp(`^ +${option.trim()}\\b.*\\)`, 'm'))
    }
  })

  it('is the command the README gives', () => {
    expect(readFileSync(join(root, 'README.md'), 'utf8')).toContain(updateCommand(false))
  })
})
