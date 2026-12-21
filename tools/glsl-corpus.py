#!/usr/bin/env python3
"""Holds the shading language compiler's accept/reject verdicts against
glslangValidator's over the shaders of the Khronos WebGL conformance suite.

  tools/glsl-corpus.py --cts <WebGL/sdk/tests> --work <dir> --probe <glsl-probe> [--extra <dir>]

It writes every shader it finds under conformance/glsl, conformance/ogles,
conformance2/glsl3 and deqp/data into <work>/shaders, runs both compilers
over them, and writes <work>/report.tsv: one line for each shader with the
two verdicts, the suite's own expectation where the test states one, and
each side's first message. <extra> is a folder of .vert/.frag files of our
own to run with them. A developer's tool: nothing in the build runs it.
"""

import argparse
import hashlib
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

SCRIPT = re.compile(r'<script\b([^>]*)>(.*?)</script>', re.S | re.I)
TYPE = re.compile(r'type\s*=\s*["\']([^"\']*)["\']', re.I)
ID = re.compile(r'id\s*=\s*["\']([^"\']*)["\']', re.I)


def expectation_of(text):
    """What the test's own comment says of the shader, when it says."""
    head = text[:600].lower()
    if 'should fail' in head or 'should not compile' in head or 'must fail' in head:
        return 'fail'
    if 'should succeed' in head or 'should compile' in head:
        return 'pass'
    return ''


def html_shaders(path):
    with open(path, encoding='utf-8', errors='replace') as handle:
        text = handle.read()
    found = []
    for attributes, body in SCRIPT.findall(text):
        kind = TYPE.search(attributes)
        kind = kind.group(1).lower() if kind else ''
        name = ID.search(attributes)
        name = name.group(1) if name else ''
        if 'x-vertex' in kind:
            stage = 'vert'
        elif 'x-fragment' in kind:
            stage = 'frag'
        elif kind in ('text/something-not-javascript', 'x-shader/x-shader'):
            lowered = (name + ' ' + os.path.basename(path)).lower()
            if 'gl_Position' in body or 'vert' in lowered or 'vshader' in lowered:
                stage = 'vert'
            elif 'gl_Frag' in body or 'frag' in lowered or 'fshader' in lowered or 'precision' in body:
                stage = 'frag'
            else:
                continue
        else:
            continue
        # A template the test's script fills in is no shader as it stands.
        if '$(' in body or '%s' in body or '${' in body:
            continue
        found.append((stage, body, name, expectation_of(body)))
    return found


CASE_VALUE = re.compile(r'(input|output|uniform)\s+(\w+)\s+(\w+)\s*=')


def parse_cases(path):
    """The cases of a dEQP .test file: (name, version, expectation, values,
    sources), the sources by 'vertex', 'fragment' or 'both'."""
    with open(path, encoding='utf-8', errors='replace') as handle:
        lines = handle.read().split('\n')
    found = []
    i = 0
    names = []
    while i < len(lines):
        line = lines[i].strip()
        words = line.split()
        if words[:1] == ['group']:
            names.append(words[1])
        elif words[:1] == ['end']:
            if names:
                names.pop()
        elif words[:1] == ['case']:
            names.append(words[1])
            version = '100'
            expect = 'pass'
            values = []
            sources = {}
            i += 1
            while i < len(lines):
                inner = lines[i].strip()
                parts = inner.split()
                if parts[:1] == ['end']:
                    break
                if parts[:1] == ['version']:
                    version = ' '.join(parts[1:])
                elif parts[:1] == ['expect']:
                    expect = parts[1]
                elif parts[:1] == ['values']:
                    block = inner
                    while '}' not in lines[i] or lines[i].count('{') > lines[i].count('}'):
                        i += 1
                        if i >= len(lines):
                            break
                        block += ' ' + lines[i].strip()
                        if lines[i].strip() == '}':
                            break
                    values = CASE_VALUE.findall(block)
                elif parts[:1] in (['vertex'], ['fragment'], ['both']) and inner.endswith('""'):
                    body = []
                    i += 1
                    while i < len(lines) and lines[i].strip() != '""':
                        body.append(lines[i])
                        i += 1
                    sources[parts[0]] = ('\n'.join(body) + '\n').replace('\\\\', '\\')
                i += 1
            found.append(('.'.join(names), version, expect, values, sources))
            names.pop()
        i += 1
    return found


def fill_template(source, fill):
    def filled(match):
        value = fill.get(match.group(1), '')
        return value.replace('\n', ' ') if match.group(2) == ':single-line' else value

    text = re.sub(r'\$\{(\w+)(:[\w-]+)?\}', filled, source)
    # The suite's sources are indented by the file's own nesting.
    return '\n'.join(line.lstrip('\t') for line in text.split('\n'))


def deqp_cases(path):
    """The shaders of a dEQP .test file, its templates filled in near enough
    for a compiler to judge them: inputs as uniforms, outputs as globals."""
    found = []
    for case_name, version, expect, values, sources in parse_cases(path):
        es3 = version.startswith('300')
        if sources:
            for stage in ('vert', 'frag'):
                source = sources.get('both') or sources.get('vertex' if stage == 'vert' else 'fragment')
                if source is None:
                    continue
                declarations = ''
                if stage == 'frag' and es3:
                    declarations += 'layout(location = 0) out mediump vec4 dEQP_FragColor;\n'
                for kind, type_name, name in values:
                    precision = '' if type_name.startswith(('bool', 'bvec')) else 'highp ' if stage == 'vert' else 'mediump '
                    if kind == 'output':
                        declarations += precision + type_name + ' ' + name + ';\n'
                    elif kind == 'input' or ('both' not in sources and '.' not in name):
                        # A case written as one source for both stages
                        # declares its own uniforms; one with a source for
                        # each has them declared for it.
                        declarations += 'uniform ' + precision + type_name + ' ' + name + ';\n'
                target = 'gl_Position' if stage == 'vert' else ('dEQP_FragColor' if es3 else 'gl_FragColor')
                fill = {
                    'DECLARATIONS': declarations, 'VERTEX_DECLARATIONS': declarations, 'FRAGMENT_DECLARATIONS': declarations,
                    'SETUP': '', 'VERTEX_SETUP': '', 'FRAGMENT_SETUP': '',
                    'OUTPUT': target + ' = vec4(1.0);', 'VERTEX_OUTPUT': target + ' = vec4(1.0);', 'FRAGMENT_OUTPUT': target + ' = vec4(1.0);',
                    'POSITION_FRAG_COLOR': target, 'FRAG_COLOR': target,
                }

                text = fill_template(source, fill)
                want = {'pass': 'pass', 'build_successful': 'pass', 'compile_fail': 'fail', 'compile_link_both_fail': 'fail'}.get(expect, '')
                found.append((stage, text, case_name, want, expect))
    return found


def shown(type_name, name):
    """An expression that makes a color of an output, whatever its type."""
    size = int(type_name[-1]) if type_name[-1].isdigit() else 1
    pad = lambda inner, n: 'vec4(%s%s)' % (inner, ', 0.5' * (4 - n))
    if type_name.startswith('mat'):
        columns = int(type_name[3])
        rows = int(type_name[-1])
        weights = ', '.join(['0.31', '0.17', '0.23', '0.41'][:columns])
        return pad('fract((%s * vec%d(%s)) * 0.37 + 0.05)' % (name, columns, weights), rows)
    if type_name in ('bool', 'bvec2', 'bvec3', 'bvec4'):
        inner = 'float(%s)' % name if size == 1 else 'vec%d(%s)' % (size, name)
        return pad('%s * 0.75 + 0.125' % inner, size)
    if type_name in ('float', 'vec2', 'vec3', 'vec4'):
        return pad('fract(%s * 0.37 + 0.05)' % name, size)
    inner = 'float(%s)' % name if size == 1 else 'vec%d(%s)' % (size, name)
    return pad('fract(%s * 0.137 + 0.05)' % inner, size)


def deqp_bundles(suite, folder):
    """The dEQP cases that are one source for both stages and are meant to
    run, as bundles tools/glsl-exec.cpp draws: each case once with its work
    in the fragment shader and once with it in the vertex shader, its inputs
    as uniforms and its outputs shown as a color. What the suite itself
    expects of the outputs is not used: OpenGL ES is the judge."""
    for version, top in (('100', 'deqp/data/gles2/shaders'), ('300', 'deqp/data/gles3/shaders')):
        es3 = version == '300'
        out = []
        for name in sorted(os.listdir(os.path.join(suite, top))):
            if not name.endswith('.test'):
                continue
            for case_name, case_version, expect, values, sources in parse_cases(os.path.join(suite, top, name)):
                source = sources.get('both')
                outputs = [(t, n) for kind, t, n in values if kind == 'output']
                if source is None or expect != 'pass' or not outputs or '${OUTPUT}' not in source:
                    continue
                # The bundle gives the version line and the default
                # precisions; every float is as precise as ours are.
                source = re.sub(r'#version (300 es|100)[ \t]*\n', '', source)
                source = re.sub(r'\b(mediump|lowp)\b', 'highp', source)
                declarations = ''.join('uniform %s %s;\n' % (t, n) for kind, t, n in values if kind == 'input')
                declarations += ''.join('%s %s;\n' % (t, n) for t, n in outputs)
                color = ' + '.join(shown(t, n) for t, n in outputs)
                color = 'fract((%s) * %s)' % (color, '1.0' if len(outputs) == 1 else '0.61')
                stem = name[:-5] + '.' + case_name
                for stage in ('fragment', 'vertex'):
                    if stage == 'fragment':
                        extra = 'out vec4 o_color;\n' if es3 else ''
                        output = ('o_color' if es3 else 'gl_FragColor') + ' = ' + color + ';'
                    else:
                        extra = ('in vec2 a_position;\nout vec4 v_color;\n' if es3 else 'attribute vec2 a_position;\nvarying vec4 v_color;\n')
                        output = 'v_color = ' + color + '; gl_Position = vec4(a_position, 0.0, 1.0);'
                    fill = {'DECLARATIONS': extra + declarations, 'SETUP': '', 'OUTPUT': output}
                    out.append('### %s.%s\n--- %s\n%s\n' % (stem, stage, stage, fill_template(source, fill)))
        with open(os.path.join(folder, 'exec-deqp-%s.txt' % version), 'w', encoding='utf-8') as handle:
            handle.write(''.join(out))
        print('%d pairs written to exec-deqp-%s.txt' % (len(out), version))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cts', required=True)
    parser.add_argument('--work')
    parser.add_argument('--probe')
    parser.add_argument('--extra')
    parser.add_argument('--deqp-bundles', help='write the dEQP cases as bundles for glsl-exec into this folder, and do nothing else')
    parser.add_argument('--jobs', type=int, default=6)
    args = parser.parse_args()
    if args.deqp_bundles:
        os.makedirs(args.deqp_bundles, exist_ok=True)
        deqp_bundles(args.cts, args.deqp_bundles)
        return

    shader_dir = os.path.join(args.work, 'shaders')
    os.makedirs(shader_dir, exist_ok=True)
    entries = []  # (file, stage, origin, expectation, note)
    seen = set()

    def add(stage, text, origin, want, note=''):
        digest = hashlib.sha1((stage + '\0' + text).encode('utf-8', errors='replace')).hexdigest()[:16]
        if digest in seen:
            return
        seen.add(digest)
        path = os.path.join(shader_dir, digest + '.' + stage)
        with open(path, 'w', encoding='utf-8', errors='replace', newline='') as handle:
            handle.write(text)
        entries.append((path, stage, origin, want, note))

    for top in ('conformance/glsl', 'conformance/ogles', 'conformance2/glsl3', 'deqp/data'):
        base = os.path.join(args.cts, top)
        for folder, _, files in sorted(os.walk(base)):
            for name in sorted(files):
                path = os.path.join(folder, name)
                relative = os.path.relpath(path, args.cts)
                if name.endswith('.html'):
                    for index, (stage, body, script_id, want) in enumerate(html_shaders(path)):
                        add(stage, body, relative + '#' + (script_id or str(index)), want)
                elif name.endswith(('.vert', '.frag')):
                    with open(path, encoding='utf-8', errors='replace') as handle:
                        add(name[-4:], handle.read(), relative, '')
                elif name.endswith('.test'):
                    for stage, text, case_name, want, expect in deqp_cases(path):
                        add(stage, text, relative + '#' + case_name, want, expect)
    if args.extra:
        for folder, _, files in sorted(os.walk(args.extra)):
            for name in sorted(files):
                if name.endswith(('.vert', '.frag')):
                    with open(os.path.join(folder, name), encoding='utf-8', errors='replace') as handle:
                        add(name[-4:], handle.read(), 'own/' + name, '')

    def glslang(entry):
        result = subprocess.run(['glslangValidator', entry[0]], capture_output=True, text=True, errors='replace')
        first = ''
        for line in result.stdout.split('\n'):
            if line.startswith('ERROR'):
                first = line
                break
        return result.returncode == 0, first

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        theirs = list(pool.map(glslang, entries))

    # A shader of the WebGL 2 suites is judged as a WebGL 2 context's
    # (capital letter), whatever version it is written in.
    def letter(entry):
        second = entry[2].startswith(('conformance2/', 'deqp/data/gles3'))
        stage = 'v' if entry[1] == 'vert' else 'f'
        return stage.upper() if second else stage

    feed = ''.join(letter(entry) + ' ' + entry[0] + '\n' for entry in entries)
    ours_run = subprocess.run([args.probe, 'batch'], input=feed, capture_output=True, text=True, errors='replace')
    ours = {}
    for line in ours_run.stdout.split('\n'):
        parts = line.split('\t')
        if len(parts) >= 3:
            ours[parts[0]] = (parts[1] == '1', parts[2])
    if ours_run.returncode != 0:
        print('the probe ended with', ours_run.returncode, file=sys.stderr)

    counts = {'both accept': 0, 'both reject': 0, 'we reject, glslang accepts': 0, 'we accept, glslang rejects': 0, 'no verdict of ours': 0}
    against_suite = 0
    with open(os.path.join(args.work, 'report.tsv'), 'w', encoding='utf-8') as report:
        report.write('verdict\tfile\torigin\texpect\tours\ttheirs\n')
        for entry, (their_ok, their_first) in zip(entries, theirs):
            if entry[0] not in ours:
                counts['no verdict of ours'] += 1
                report.write('MISSING\t%s\t%s\t%s\t\t\n' % (entry[0], entry[2], entry[3]))
                continue
            our_ok, our_first = ours[entry[0]]
            if our_ok and their_ok:
                verdict = 'both accept'
            elif not our_ok and not their_ok:
                verdict = 'both reject'
            elif their_ok:
                verdict = 'we reject, glslang accepts'
            else:
                verdict = 'we accept, glslang rejects'
            counts[verdict] += 1
            wrong = (entry[3] == 'pass' and not our_ok) or (entry[3] == 'fail' and our_ok)
            if wrong:
                against_suite += 1
            report.write('%s%s\t%s\t%s\t%s\t%s\t%s\n' % (verdict, ' (AGAINST THE SUITE)' if wrong else '', entry[0], entry[2], entry[3] + ('/' + entry[4] if entry[4] else ''), our_first, their_first))
    print('%d shaders' % len(entries))
    for name, count in counts.items():
        print('%6d  %s' % (count, name))
    print('%6d  of our verdicts are against what the suite itself expects' % against_suite)


if __name__ == '__main__':
    main()
