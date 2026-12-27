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
        # Fixed GitHub-hosted labels only; the dispatch flag just picks one.
        self.assertLessEqual(set(re.findall(r'runs-on: (.*)', workflow)), {
            'ubuntu-24.04', '*vm_runner',
            "&vm_runner ${{ inputs.arm64_host && matrix.arch == 'aarch64' && "
            "'ubuntu-24.04-arm' || 'ubuntu-24.04' }}",
        })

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

    def test_labeler_never_runs_pull_request_code(self):
        workflow = code(WORKFLOWS / 'labeler.yml')
        self.assertNotIn('pull_request_target', workflow)
        self.assertNotIn('actions/checkout', workflow)
        # Whole lines: an appended "|| ..." must not pass.
        self.assertIn('\n    if: github.event.pull_request.head.repo.full_name'
                      ' == github.repository\n', workflow)
        self.assertIn('\n  contents: read\n  issues: write\n'
                      '  pull-requests: write\n', workflow)
        self.assertRegex(workflow, r'uses: srvaroa/labeler@[0-9a-f]{40}\s')

    def test_pvs_studio_secrets_stay_on_release_branches(self):
        workflow = code(WORKFLOWS / 'pvs-studio.yml')
        self.assertIn("\n    branches: [ main, 'releases/**' ]\n", workflow)
        self.assertIn("\n    if: >-\n"
                      "      github.ref_type == 'branch' &&\n"
                      "      (github.ref_name == 'main' || "
                      "startsWith(github.ref_name, 'releases/')) &&\n"
                      "      github.actor != 'dependabot[bot]'\n"
                      "    runs-on:", workflow)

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
