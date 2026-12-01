# OBS SCM Sync

Every OBS package of AtropOS takes its sources from a directory of
https://github.com/ahjolinna/AtropOS-Linux, set as the package's SCM Sync
URL:

    https://github.com/ahjolinna/AtropOS-Linux.git?subdir=DIRECTORY#main

Set it on each package. Do not set it on the project: a project URL would
also turn `docs`, `screenshots`, and `scripts` into packages.

| Directory | OBS project | OBS package |
|---|---|---|
| aether | home:ahjolinna | aether |
| assistant | home:ahjolinna | assistant |
| atychia | home:ahjolinna | atychia |
| check | home:ahjolinna | atropos-check |
| grub | home:ahjolinna | grub |
| installer | home:ahjolinna:images | agama-installer-AtropOS |
| nvidia | home:ahjolinna | atropos-nvidia |
| otium | home:ahjolinna | otium |
| packagekit | home:ahjolinna | packagekit |
| patterns | home:ahjolinna | patterns-atropos |
| performance | home:ahjolinna | atropos-performance |
| plasma6-login-manager | home:ahjolinna | plasma-login-manager |
| plymouth | home:ahjolinna | plymouth |
| products | home:ahjolinna:images | agama-products-atropos |
| release | home:ahjolinna | atropos-release |
| splash | home:ahjolinna | splash |
| vole | home:ahjolinna | atropos-vole |
| wallpapers | home:ahjolinna | wallpapers |
| zsh-autosuggestions | home:ahjolinna | zsh-autosuggestions |
| zsh-completions | home:ahjolinna | zsh-completions |
| zsh-history-substring-search | home:ahjolinna | zsh-history-substring-search |
| zsh-syntax-highlighting | home:ahjolinna | zsh-syntax-highlighting |

`scripts/obs-sync.sh` has the same table. `scripts/validate-configs.sh`
fails when a directory with a `.spec` or `.kiwi` file has no row there.

Every package archive in this repository is in git, except
`plasma6-login-manager`, which fetches its archive from the `_service`.

## How OBS hears about a push

OBS does not poll git. The **OBS sync** GitHub Actions workflow
(`.github/workflows/obs-sync.yml`) runs on every push to `main`. It runs
`scripts/obs-sync.sh`, which maps the directories the push changed to
their packages and asks OBS to sync just those:

    POST https://api.opensuse.org/trigger/runservice?project=PROJECT&package=PACKAGE
    Authorization: Token OBS_TOKEN

That is what `osc token --trigger` sends. A push that changes only
`scripts`, `docs` or other directories without a package syncs nothing.
A push to a new branch, or a forced push whose old commit is gone, syncs
every package.

To sync by hand: Actions, OBS sync, Run workflow. Leave the field empty
for every package, or name packages or directories, for example
`assistant installer`. From a terminal:
`osc service remoterun home:ahjolinna PACKAGE`.

Check what a push would sync, without OBS:

    scripts/obs-sync.sh --dry-run BEFORE AFTER

### The token

One `runservice` token that is not bound to a package serves every
package, in both projects:

    osc token --create --operation runservice

Test it on one package:

    osc token --trigger TOKEN_STRING --operation runservice home:ahjolinna assistant

Store the token string as the repository secret `OBS_TOKEN`
(`gh secret set OBS_TOKEN`, which asks for the value). Do not put it in a
file in this repository.

### Adding a package

1. Create the package in OBS with its SCM Sync URL.
2. Add a row to the table in `scripts/obs-sync.sh` and to the table above.
3. Push. The workflow syncs it.

No webhook and no new token are needed.

## Why not one webhook per package

That is how this started: one `runservice` token bound to each package,
and one GitHub webhook to `https://build.opensuse.org/trigger/webhook?id=ID`
for each token. GitHub allows at most 20 webhooks per event on a
repository, so the 21st package (assistant) could not get one. Every push
also sent all of them, so OBS synced every package for any change.

OBS's own workflow integration (`.obs/workflows.yml` with a workflow
token) needs only one webhook, but its documentation does not say that
`trigger_services` updates a scmsync package. The SCM bridge chapter says
"workflows inside of OBS are not working anymore or are limited". It also
needs a GitHub token stored in OBS, and it would sync every package on
every push.
