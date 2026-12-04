// Compatibility entry for existing repository scripts.
import {runBuild} from '../packages/plugin-cli/src/build.mjs'
import path from 'node:path'

await runBuild(path.resolve(process.argv[2] ?? '.'), {}, false)
