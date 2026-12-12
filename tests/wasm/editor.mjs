// Playground editor test: the completion sources of website/playground/js/editor.js offer what fits
// the cursor's context. Run by `make playground` after the bundle and completion data are copied.

import { EditorState, CompletionContext } from '../../website/playground/codemirror.js';
import { ready, sources, LANGS } from '../../website/playground/js/editor.js';

await ready;

function check(ok, what) {
	console.log(`${ok ? 'ok  ' : 'FAIL'} ${what}`);
	if (!ok) process.exit(1);
}

// The labels offered at the `|` of text.
function complete(lang, text) {
	const pos = text.indexOf('|');
	const state = EditorState.create({ doc: text.replace('|', ''), extensions: LANGS[lang]() });
	const result = sources[lang](new CompletionContext(state, pos, true));
	return { labels: (result?.options ?? []).map((o) => o.label), result };
}

let r = complete('scheme', '(en|');
check(r.labels.includes('endpoint') && r.labels.includes('device') && !r.labels.includes('port'), 'Scheme, top level: endpoint and device, no endpoint keys');
r = complete('scheme', '(endpoint (transport tcp) (p|');
check(r.labels.includes('port') && !r.labels.includes('unit-id'), 'Scheme, in (endpoint ...): its keys only');
const P = '(device (id (modbus 1)) (point "p" (id (modbus (holding 0))) ';
r = complete('scheme', `${P}; (endpoint\n  "(x" (ra|`);
check(r.labels.includes('ramp') && r.labels.includes('sine') && !r.labels.includes('unit-id'), 'Scheme, in (point ...) past a comment and a string: behaviours');
r = complete('scheme', `${P}(ramp (f|`);
check(r.labels.includes('from') && r.labels.includes('every-ms'), 'Scheme, in (ramp ...): its entries');
check(r.result.from === `${P}(ramp (`.length, 'Scheme: the completion replaces the word after the parenthesis');

const M = '(device (machine pump (initial idle) (var speed 0) (var armed #f) (state idle) (state run)\n';
r = complete('scheme', `${M} (state s2 (on-tick (set! sp|`);
check(r.labels.includes('speed') && r.labels.includes('armed') && !r.labels.includes('self'), 'Scheme: machine vars in a handler');
check(r.result.options.find((o) => o.label === 'speed').detail === 'var in (machine pump)' && r.result.options[0].type === 'variable', 'Scheme: var detail and type');
r = complete('scheme', `${M} (state s2 (on-tick (when (> (+ speed 1) a|`);
check(r.labels.includes('armed') && r.result.from === `${M} (state s2 (on-tick (when (> (+ speed 1) `.length, 'Scheme: nested expression, from at the symbol start');
r = complete('scheme', `${M} (transition idle |`);
check(r.labels.join() === 'idle,run', 'Scheme: state names as the transition target');
r = complete('scheme', `${M} (transition |`);
check(r.labels.join() === 'idle,run', 'Scheme: state names as the transition source');
r = complete('scheme', `${M} (transition idle run (when |`);
check(r.labels.includes('speed') && !r.labels.includes('idle'), 'Scheme: variables, not states, in a trigger');
r = complete('scheme', '(device (machine m (initial i|');
check(r.result === null, 'Scheme: nothing to offer gives no result');
r = complete('scheme', '(machine m (initial a) (var n-2x 0) (state a (on-tick (set! n-|');
check(r.labels.join() === 'n-2x', 'Scheme: dashes and digits in names');
r = complete('scheme', '(define-action ramp (param step 1) (var seen 0) (set! seen (+ seen st|');
check(r.labels.includes('step') && r.labels.includes('seen') && r.labels.includes('self'), 'Scheme: define-action params, vars and self');
check(r.result.options.find((o) => o.label === 'step').detail === 'param of (define-action ramp)', 'Scheme: param detail');
r = complete('scheme', `(device (point "p" (id (modbus (holding 0))) readable (on-read (var n 0) (set! self (+ n |`);
check(r.labels.includes('n') && r.labels.includes('self'), 'Scheme: inline on-read var and self');
r = complete('scheme', '(device (machine m (initial a) (var n 0) (state a) (on-write (holding 0) (set! |');
check(r.labels.includes('n') && !r.labels.includes('self'), 'Scheme: machine on-write has no self');
r = complete('scheme', `${M} (state s3))\n(machine other (initial a) (var o 0) (state a (on-tick (set! |`);
check(r.labels.join() === 'o', 'Scheme: no leak from another machine');
r = complete('scheme', '(define-action a1 (param p 1) (set! self p))\n(machine m (initial a) (var v 0) (state a (on-tick (set! |');
check(r.labels.join() === 'v', 'Scheme: no leak from an action into a machine');
r = complete('scheme', `${M} (state s3)))\n(device (holding 0 (static 1)) (coil 0 (static |`);
check(r.result === null, 'Scheme: nothing at the top level');
r = complete('scheme', `${M} (state s2 (on-tick (set! (holding 0) "sp|`);
check(r.result === null, 'Scheme: nothing inside a string');
r = complete('scheme', `${M} (state s2 (on-tick ; sp|`);
check(r.result === null, 'Scheme: nothing inside a comment');
r = complete('scheme', `${M} (state s2 (on-tick (se|`);
check(!r.labels.includes('speed') && r.result.from === `${M} (state s2 (on-tick (`.length, 'Scheme: after ( the keys, as before');

r = complete('c', 'elk_device_set_v|');
check(r.labels.includes('elk_device_set_value') && r.labels.includes('ELK_HOLDING'), 'C: functions and constants');
const set = r.result.options.find((o) => o.label === 'elk_device_set_value');
check(typeof set.apply === 'function' && /elk_value_t ?\* ?value/.test(set.detail), 'C: a function inserts its parameters and shows its prototype');
r = complete('c', 'options.po|');
check(r.labels.includes('port') && !r.labels.includes('elk_create'), 'C: struct fields after a dot');
r = complete('c', 'elk_endpoint_options_t opts[2];\nopts[0].po|');
check(r.labels.includes('port') && !r.labels.includes('elk_create'), 'C: struct fields after an index');

const CSRC = `#define LIMIT 10
#define SQ(x) ((x) * (x))
typedef struct node { int v; } node_t;
enum color { RED, GREEN = 2 };
int counter;
static const char *label = "x";
int helper(int a);
int later_global;
int work(int count, char *name, int (*cb)(int), int arr[]) {
	elk_ctx_t *ctx = NULL;
	char buf[8];
	int a, b = 2;
	{ int inner = 1; }
	for (int i = 0; i < 3; i++) { int body = i; |BODY| }
	|AFTER|
	int after_cursor;
}
int other(void) { int secret = 1; return secret; }
int helper(int a) { return a; }
`;
const at = (mark) => complete('c', CSRC.replace(/\|(\w+)\|/g, (m, n) => (n === mark ? '|' : '')));
r = at('AFTER');
check(['count', 'name', 'cb', 'arr', 'ctx', 'buf', 'a', 'b'].every((n) => r.labels.includes(n)), 'C scope: parameters and earlier locals, pointers, arrays and `int a, b`');
check(!r.labels.includes('after_cursor') && !r.labels.includes('inner') && !r.labels.includes('i') && !r.labels.includes('body'), 'C scope: no later local, closed block local or for variable');
check(!r.labels.includes('secret'), 'C scope: no local of another function');
check(['counter', 'label', 'helper', 'later_global', 'other', 'work', 'node_t', 'node', 'color', 'RED', 'GREEN', 'LIMIT', 'SQ'].every((n) => r.labels.includes(n)), 'C scope: globals, functions, typedefs, tags, enumerators and macros');
check(r.labels.includes('elk_device_set_value') && r.labels.includes('ELK_HOLDING'), 'C scope: elk.h items are still offered');
check(r.result.options.find((o) => o.label === 'ctx').detail === 'elk_ctx_t * (local)' && r.result.options.find((o) => o.label === 'count').detail === 'int (param)', 'C scope: names carry their declared type');
r = at('BODY');
check(r.labels.includes('i') && r.labels.includes('body') && r.labels.includes('buf') && !r.labels.includes('after_cursor'), 'C scope: the for variable and body locals inside the loop');
r = complete('c', 'int g;\nint f(int p) { int q = 1; fo| }');
check(r.labels.includes('p') && r.labels.includes('q') && r.labels.includes('g') && !r.labels.includes('fo'), 'C scope: the identifier being typed is not offered as itself');
r = complete('c', 'int f(int a) { int b = 1; |');
check(r.labels.includes('a') && r.labels.includes('b'), 'C scope: an unfinished function still sees its names');
r = complete('c', 'int f(int a) { // a|\n}');
check(r.result === null, 'C scope: nothing inside a comment');
r = complete('c', 'int f(void) { const char *s = "mog|"; }');
check(r.result === null, 'C scope: nothing inside a string');
r = complete('c', 'int f(void) { elk_endpoint_options_t opts; elk_ctx_t *ctx; opts.|');
check(r.labels.includes('port') && !r.labels.includes('retries') && !r.labels.includes('elk_create'), 'C scope: only the fields of the local\'s elk struct type');

r = complete('python', 'import elk\nctx = elk.Context()\ndev = ctx.add_device(1)\ndev.add_p|');
check(r.labels.includes('add_point') && r.result.options.every((o) => o.detail.startsWith('Device.')), 'Python: dev = ctx.add_device() gives Device members');
r = complete('python', 'import elk\nc = elk.Client("tcp")\nc.read_h|');
check(r.labels.includes('read_holding_registers') && r.result.options.every((o) => o.detail.startsWith('Client.')), 'Python: c = elk.Client() gives Client members');
r = complete('python', 'elk.Cl|');
check(r.labels.includes('Client') && r.labels.includes('Context'), 'Python: package names after elk.');

// Python names in scope.
const names = (text) => complete('python', text).labels;
const detail = (text, label) => complete('python', text).result.options.find((o) => o.label === label)?.detail;
const top = 'import elk\nimport os.path as osp\nfrom json import loads, dumps as dump\nlimit = 3\na, (b, c) = 1, (2, 3)\ncount += 1\nfor i, j in []:\n\tpass\nwith open("f") as fh:\n\tpass\ntry:\n\tpass\nexcept ValueError as err:\n\tpass\ndef helper(): pass\nclass Gadget: pass\n';
r = names(`${top}li|`);
check(['elk', 'osp', 'loads', 'dump', 'limit', 'a', 'b', 'c', 'count', 'i', 'j', 'fh', 'err', 'helper', 'Gadget'].every((n) => r.includes(n)) && !r.includes('os') && !r.includes('json'),
	'Python, module level: assigned, imported, def, class, for, with and except names');
check(detail(`${top}li|`, 'helper') === 'global' && detail(`${top}li|`, 'osp') === 'import', 'Python: details global and import');
check(r.indexOf('limit') < r.indexOf('Client') && complete('python', `${top}li|`).result.options.find((o) => o.label === 'limit').boost > 0, 'Python: user names come first');
check(!names('lim|').includes('lim'), 'Python: the word being typed is not offered to itself');
check(!names('x = 1\n# comment x|').length && !names('x = 1\ns = "x|"').length, 'Python: nothing in comments and strings');

const fns = 'g1 = 1\ndef one(p, q=g1, *rest, r: int = 2, **kw):\n\tloc = 1\n\tdef inner(z): pass\n\tx@1\ndef two(other):\n\thidden = 2\nclass K:\n\tattr = 1\n\tdef method(self):\n\t\tx@2\n\tattr2 = 3\n';
r = names(fns.replace('@1', '|').replace('@2', ''));
check(['p', 'q', 'rest', 'r', 'kw', 'loc', 'inner', 'g1', 'one', 'two', 'K'].every((n) => r.includes(n)) && !r.includes('z') && !r.includes('other') && !r.includes('hidden'),
	'Python, in a function: parameters, locals, nested def and module names; no names of other functions');
check(detail(fns.replace('@1', '|').replace('@2', ''), 'p') === 'param' && detail(fns.replace('@1', '|').replace('@2', ''), 'loc') === 'local', 'Python: details param and local');
r = names(fns.replace('@2', '|').replace('@1', ''));
check(r.includes('self') && r.includes('g1') && r.includes('K') && !r.includes('attr') && !r.includes('attr2') && !r.includes('p') && !r.includes('loc'),
	'Python: class body names are not visible in a method');
r = names('class K:\n\tattr = 1\n\tdef m(self): pass\n\tx|');
check(r.includes('attr') && r.includes('m') && !r.includes('self'), 'Python: class body names are visible in the class body');
r = names('sq = [v * 2 for v in range(3) if v]\nmap2 = {k: w for k, w in []}\nf = lambda lam, d=1: l|');
check(r.includes('lam') && r.includes('d') && !r.includes('v') && !r.includes('w') && !r.includes('k'), 'Python: lambda parameters; comprehension variables stay inside');
r = names('sq = [va|r for var in range(3)]');
check(r.includes('var'), 'Python: comprehension variable inside the comprehension');
r = names('sq = [var for var in range(3)]\nx = (cnt := 4)\nw|');
check(r.includes('cnt') && !r.includes('var'), 'Python: walrus binds in the enclosing scope');

const perFn = 'import elk\ndef a():\n\tdev = elk.Device(1)\n\tdev.add_p|\ndef b():\n\tdev = elk.Client("tcp")\n\tdev.read_h|\n';
r = complete('python', perFn.replace('\tdev.read_h|', '\tdev.read_h'));
check(r.labels.includes('add_point') && r.result.options.every((o) => o.detail.startsWith('Device.')), 'Python: x. resolves the assignment in the first function');
r = complete('python', perFn.replace('\tdev.add_p|', '\tdev.add_p').replace(/read_h\|/, 'read_h|'));
check(r.labels.includes('read_holding_registers') && r.result.options.every((o) => o.detail.startsWith('Client.')), 'Python: x. resolves the assignment in the second function');
r = complete('python', 'def f(thing: elk.Client):\n\tthing.read_h|');
check(r.labels.includes('read_holding_registers') && r.result.options.every((o) => o.detail.startsWith('Client.')), 'Python: x. uses a parameter annotated elk.Client');
r = complete('python', 'from elk import Device\ndef f(thing: Device):\n\tthing.add_p|');
check(r.labels.includes('add_point') && r.result.options.every((o) => o.detail.startsWith('Device.')), 'Python: x. uses a parameter annotated Device');
check(detail('def f(thing: elk.Client):\n\tth|', 'thing') === 'param (Client)', 'Python: a known class shows in the detail');
r = names('def f(par):\n\tloc = 1\n\t|');
check(r.includes('par') && r.includes('loc'), 'Python: an indented blank line is inside the function');
r = names('def f(par):\n\tloc = 1\n|');
check(!r.includes('par') && !r.includes('loc') && r.includes('f'), 'Python: a blank line at column 0 is back at module level');

console.log('playground editor test passed');
