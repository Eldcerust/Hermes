export const localDocs = [
  'docs/**/*.{md,mdx}',
  'rust/**/README.md',
  'rust/**/docs/**/*.{md,mdx}',
  'mcpp/**/README.md',
  'mcpp/**/docs/**/*.{md,mdx}',
]

export const companionRoot = 'target/docs-content/companions'

export const remoteSources = [
  {
    id: 'hestia-rs',
    title: 'Hestia-rs',
    repository: 'Open-Pantheon/hestia',
    revision: 'f8af72d11f1883f594c92d16484d0b4d86904629',
    license: 'GPL-3.0',
    paths: [
      'README.md',
      'docs/ARCHITECTURE.md',
      'docs/FRONTENDS.md',
      'docs/ROADMAP.md',
      'docs/VIDEO.md',
      'docs/RESEARCH.md',
      'docs/QUIC-VALIDATION.md',
    ],
  },
  {
    id: 'hermes-kms',
    title: 'Hermes-KMS',
    repository: 'Open-Pantheon/Hermes-KMS',
    revision: 'ba9aeb854d2b7368188a905598aa0217a855207a',
    license: 'GPL-2.0',
    paths: [
      'README.md',
      'CHANGELOG.md',
      'docs/configfs.md',
      'docs/driver-design.md',
      'docs/hdr-capture.md',
      'docs/installer-contract.md',
      'docs/references.md',
      'docs/releases/v0.4.1.md',
      'docs/roadmap.md',
    ],
  },
]

export function companionPath(source, path) {
  return `${companionRoot}/${source.id}/${path}`
}
