import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
WORKFLOWS = ROOT / '.github/workflows'


def code(path):
    """Workflow text without comment lines."""
    return '\n'.join(line for line in path.read_text().splitlines()
                     if not line.lstrip().startswith('#'))


class PlatformWorkflowTest(unittest.TestCase):
    def test_vm_actions_stay_in_the_isolated_workflow(self):
        paths = list(WORKFLOWS.glob('*.y*ml'))
        paths += (ROOT / '.github/actions').rglob('*.y*ml')
        users = [p.name for p in paths if 'vmactions/' in code(p)]
        self.assertEqual(users, ['vm.yml'])

    def test_vm_workflow_grants_nothing(self):
        workflow = code(WORKFLOWS / 'vm.yml')
        self.assertIn('\npermissions: {}\n', workflow)
        self.assertIn('\ncache-mode: none\n', workflow)
        self.assertEqual(workflow.count('permissions:'), 1)
        self.assertEqual(workflow.count('cache-mode:'), 1)
        for forbidden in ('secrets', 'github.token', 'environment:',
                          'pull_request_target', 'workflow_run',
                          'workflow_call', 'self-hosted'):
            self.assertNotIn(forbidden, workflow)
        # Fixed GitHub-hosted labels only: the dispatch flag selects between
        # them and never reaches runs-on as text.
        hosts = set(re.findall(r'runs-on: (.*)', workflow))
        self.assertIn('ubuntu-24.04', hosts)
        self.assertLessEqual(hosts, {
            'ubuntu-24.04',
            "&vm_runner ${{ inputs.arm64_host && matrix.arch == 'aarch64' && "
            "'ubuntu-24.04-arm' || 'ubuntu-24.04' }}",
            '*vm_runner',
        })
        self.assertEqual(workflow.count('runs-on: *vm_runner'), 2)
        self.assertRegex(
            workflow,
            r'(?ms)^      arm64_host:\n.*?^        default: false$',
        )
        self.assertIn(
            'group: ${{ github.workflow }}-${{ github.ref }}-${{ inputs.arm64_host || false }}',
            workflow,
        )
        self.assertNotRegex(
            workflow,
            r'(?m)^[ \t]*- \{release: .*arch: powerpc64',
        )

    def test_vm_step_is_pinned_restricted_and_last(self):
        jobs = re.split(r'(?m)^  (?=[\w-]+:$)',
                        code(WORKFLOWS / 'vm.yml').split('\njobs:\n')[1])[1:]
        self.assertGreater(len(jobs), 0)
        for job in jobs:
            name = job.split(':')[0]
            with self.subTest(job=name):
                uses = re.findall(r'uses: (\S+)', job)
                self.assertEqual(len(uses), 1)
                self.assertRegex(uses[0],
                                 r'^vmactions/[\w-]+-vm@[0-9a-f]{40}$')
                tail = job.split('uses: ')[1]
                self.assertNotRegex(tail, r'(?m)^      - ')
                for setting in ('copyback: false', 'disable-cache: true',
                                'debug-on-error: false', "token: ''"):
                    self.assertIn(f'\n          {setting}\n', tail)
                # Push-only transfers: nfs and sshfs are live mounts.
                self.assertRegex(
                    tail, r'(?m)^          sync: (rsync|'
                          r"\$\{\{ matrix\.sync \|\| 'rsync' \}\})$")
                for method in re.findall(r'\bsync: *([^\s$},]+)', job):
                    self.assertIn(method, ('rsync', 'scp'))

    def test_labeler_uses_allowed_event_and_skips_fork_writes(self):
        workflow = code(WORKFLOWS / 'labeler.yml')
        self.assertIn(
            "\n  pull_request:\n    types: [opened, reopened, synchronize]\n",
            workflow,
        )
        self.assertNotIn('pull_request_target', workflow)
        self.assertIn(
            "\n    if: github.event.pull_request.head.repo.full_name == github.repository\n",
            workflow,
        )
        self.assertIn("\n  contents: read\n  issues: write\n  pull-requests: write\n",
                      workflow)
        self.assertRegex(
            workflow,
            r'(?m)^        uses: srvaroa/labeler@[0-9a-f]{40}(?:\s+#.*)?$',
        )
        self.assertIn('use_local_config: false', workflow)
        self.assertNotIn('actions/checkout', workflow)

    def test_pvs_studio_runs_only_where_its_environment_deploys(self):
        workflow = code(WORKFLOWS / 'pvs-studio.yml')
        push = re.search(r'(?m)^  push:\n    branches: \[(.*)\]$', workflow)
        self.assertIsNotNone(push)
        self.assertEqual([b.strip(" '") for b in push.group(1).split(',')],
                         ['main', 'releases/**'])
        gate = re.search(r'(?m)^    if: >-\n((?:      .*\n)+)', workflow)
        self.assertIsNotNone(gate)
        normalized_gate = re.sub(r'\s+', ' ', gate.group(1)).strip()
        self.assertEqual(
            normalized_gate,
            "github.ref_type == 'branch' && "
            "(github.ref_name == 'main' || "
            "startsWith(github.ref_name, 'releases/')) && "
            "github.actor != 'dependabot[bot]'",
        )
        self.assertIn('\n    environment: PVS-Studio\n', workflow)

    def test_emulated_guests_stretch_the_runtime_waits(self):
        workflow = code(WORKFLOWS / 'vm.yml')
        scale = ("${{ matrix.arch == 'x86_64' && '1' "
                 "|| matrix.arch == 'sparc64' && '8' || '4' }}")
        self.assertIn('TEST_NGINX_TIME_SCALE: &vm_time_scale ' + scale,
                      workflow)
        for name in ('freebsd', 'openbsd', 'netbsd'):
            job = re.split(r'(?m)^  (?=[\w-]+:$)',
                           workflow.split(f'\n  {name}:\n')[1])[0]
            with self.subTest(job=name):
                if name != 'freebsd':
                    self.assertIn('TEST_NGINX_TIME_SCALE: *vm_time_scale', job)
                self.assertIn('\n          envs: TEST_NGINX_TIME_SCALE\n', job)

    def test_omnios_uses_incremental_traversal_only(self):
        workflow = code(WORKFLOWS / 'vm.yml')
        job = workflow.split('\n  omnios:\n', 1)[1]
        self.assertIn('\n      TEST_NGINX_TRAVERSALS: incremental\n', job)
        self.assertIn('\n          envs: TEST_NGINX_TRAVERSALS\n', job)

        runner = (ROOT / 't/portable_test.sh').read_text()
        self.assertIn('both|incremental|pooled', runner)

    def test_nginx_version_matches_ci_mainline(self):
        matrix = (ROOT / 't/ci_matrix.pl').read_text()
        mainline = re.search(r"name => 'mainline', nginx => '([\d.]+)'",
                             matrix).group(1)
        for name in ('vm.yml', 'arch.yml'):
            with self.subTest(workflow=name):
                self.assertIn(f"NGINX_VERSION: '{mainline}'",
                              code(WORKFLOWS / name))


if __name__ == '__main__':
    unittest.main()
