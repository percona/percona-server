# GitHub Actions event policies

GitHub blocks `pull_request_target` by default on this public repository.
The title checker needs that event to run the checker from the default
branch. The build workflow needs it to authorize fork PRs before provisioning
a runner.

GitHub enforces these policies in repository settings. Run the commands
from the root of the PR branch (`PS-12362-8.4`) before merge or from an
up-to-date `8.4` checkout after merge. A repository administrator activates
the title checker policy first. Creating the first event policy lifts
GitHub's default block on `pull_request_target` across the repository.
At that point `builds.yml` can also start on fork PRs.

```sh
gh api --method POST -H 'X-GitHub-Api-Version: 2026-03-10' \
  repos/percona/percona-server/actions/policies \
  --input .github/actions-policies/pr-commit-subjects.json
```

On the next PR opened, updated with new commits, reopened, or edited against
8.0, 8.4, 9.7, or trunk, confirm that **Check PR title and commit subjects**
runs and reports its verdict. A fork or same-repository PR works for this
check. Then activate the build policy.

```sh
gh api --method POST -H 'X-GitHub-Api-Version: 2026-03-10' \
  repos/percona/percona-server/actions/policies \
  --input .github/actions-policies/builds.json
```

Use the build policy ID returned by the second command in place of
`POLICY_ID` below. Confirm that enforcement is `active`, the workflow path
is `.github/workflows/builds.yml`, and the allowed events match `builds.json`.

```sh
gh api -H 'X-GitHub-Api-Version: 2026-03-10' \
  repos/percona/percona-server/actions/policies/POLICY_ID \
  --jq '{enforcement, conditions, rules}'
```

The following runs verify build behavior. They can also start with only the
title checker policy in place, so use the API check above to confirm that
the build policy was applied. For PR builds, choose a change that passes
the path filters in `builds.yml`.

- On a same-repository PR to 8.4, confirm that the `pull_request` run starts
  the arm64 build.
- On a fork PR to 8.4 by an author with write access, confirm that the
  `pull_request_target` run passes authorization and starts the arm64 build.
- On the next nightly, confirm that the dispatched `builds` run on 8.4 starts
  both arm64 and amd64 builds.

To find an existing policy ID by name, run
`gh api repos/percona/percona-server/actions/policies`. To update a policy,
use its creation command above with `--method PUT` and append `/POLICY_ID`
to the endpoint.

To roll back fork builds, replace the existing build policy with one that
allows only `pull_request` and `workflow_dispatch`. Deleting the build policy
would still allow fork builds while the title checker policy exists. Use
the **build policy ID** for this update.

```sh
jq '(.rules[] | select(.type == "restrict_action_events")
     .parameters.allowed_events) -= ["pull_request_target"]' \
  .github/actions-policies/builds.json |
  gh api --method PUT -H 'X-GitHub-Api-Version: 2026-03-10' \
    repos/percona/percona-server/actions/policies/POLICY_ID --input -
```
