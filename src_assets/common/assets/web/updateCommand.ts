const installer = 'https://raw.githubusercontent.com/Open-Pantheon/Hermes/main/scripts/install.sh'

/**
 * The command that updates an installed Hermes package. The installer picks
 * the package for the distribution, and without `--nightly` it only looks at
 * stable releases.
 */
export function updateCommand(nightly: boolean): string {
  return `curl -fsSL ${installer} | bash -s -- --update${nightly ? ' --nightly' : ''}`
}
