#!/bin/bash
# usage: wait-for-pull-requests.sh [number of a pull request to skip]...
# Waits for open pull requests to judge, then prints the number and last commit of each.
export skippedNumbers="$*"
while true; do
	ready=$(gh pr list --json number,headRefOid,commits,comments,statusCheckRollup --jq '.[]
		| .commits[-1].committedDate as $committed
		| select(.number as $number | $ENV.skippedNumbers | split(" ") | index("\($number)") | not)
		| select(all(.statusCheckRollup[]; (.conclusion // .state) == "SUCCESS"))
		| select(now - ($committed | fromdate) > 30 * 60)
		| select(.comments[-1] | .author.login != "cristan" or .createdAt < $committed)
		| "\(.number) \(.headRefOid)"')
	if [ -n "$ready" ]; then
		echo "$ready"
		exit
	fi
	sleep 300
done
