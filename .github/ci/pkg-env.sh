# Sourced on the runner. Image digests are the gitlab.com package lane's.
# shellcheck shell=bash disable=SC2034
DEBIAN_IMAGE=debian@sha256:d7e12182ce18b85b93007c1dedf31f2d29e01ccf3182cc4017c709b6259bc132
UBUNTU_IMAGE=ubuntu@sha256:513c074113a871b51a8d16ab445c88779d6452d937a164fb5cc479f32668a41d
FEDORA_IMAGE=fedora@sha256:43b29f65a41eb9c35e1cd5323e3bdf3b655c2357a9f4f1ff2f9c2798e5045d80
TUMBLEWEED_IMAGE=opensuse/tumbleweed@sha256:1f6d27e99973633290264cc85b0b6b9f61cf352d236b3ac10a55f037e38ce5ab

# The GitLab checkout path: the validators' leak scans look for /builds/.
CI_ROOT=/builds/lightning-matrix/lightning

# Stand-ins for the GitLab variables the packaging scripts read.
lane_env=(
    -e CI=true
    -e CI_PROJECT_DIR="$CI_ROOT"
    -e CI_COMMIT_SHA="$GITHUB_SHA"
    -e CI_PIPELINE_ID="$GITHUB_RUN_ID"
    -e CI_JOB_ID="$GITHUB_RUN_ID-$GITHUB_JOB"
    -e CI_RUNNER_DESCRIPTION="GitHub-hosted runner"
    -e CI_RUNNER_ID="${RUNNER_NAME:-github}"
    -e CI_RUNNER_TAGS="ubuntu-24.04"
    -e SOURCE_REF="$GITHUB_SHA"
    -e EXPECTED_SOURCE_SHA="$GITHUB_SHA"
    -e LIGHTNING_SOURCE_FROM_CHECKOUT=true
    # Only compared as a string; nothing is fetched from it.
    -e LIGHTNING_REPOSITORY=https://gitlab.smetonis.net/Mizerd/lightning.git
    -e PUBLISH_PACKAGES=false
    -e BUILD_TYPE=Release
    -e BUILD_JOBS=4
    -e DEBIAN_FRONTEND=noninteractive
)
