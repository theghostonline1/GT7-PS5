// What the console app's own server.js makes of a server's /__status (signin_test.py gives it one on stdin):
//   node phase_test.mjs   prints {phase, works}: the state on its first screen, and whether it counts as a start that works;
//   and refused: the console's own refusal to start the game, when there is one (diag_test.py)
import {readFileSync} from 'node:fs';
import {registerHooks} from 'node:module';

const STUBS = {
  '@ps5-react/core': `
    const none = () => { throw new Error('no such file'); };
    export const FileSystem = {dataDir: '/nonexistent', readFile: none, writeFile: none, stat: none, readDir: none, readdir: none, exists: () => false};
    export const Downloads = {};
    export const Http = {request: none};`,
  react: 'export const useCallback = 0, useEffect = 0, useRef = 0, useState = 0;',
};
registerHooks({
  resolve: (name, context, next) => (STUBS[name] ? {url: `stub:${name}`, shortCircuit: true} : next(name, context)),
  load: (url, context, next) => (url.startsWith('stub:') ? {format: 'module', source: STUBS[url.slice(5)], shortCircuit: true}
    : next(url, url.includes('/app/') ? {...context, format: 'module'} : context)),
});

const {phaseOf, provenOnline, startRefused} = await import('../app/gt7-server/src/data/server.js');
const status = JSON.parse(readFileSync(0, 'utf8'));
const refused = startRefused(status);
console.log(JSON.stringify({phase: phaseOf(true, false, status), works: provenOnline(status), ...(refused && {refused})}));
