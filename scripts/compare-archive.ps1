#requires -Version 7.0
. (Join-Path $PSScriptRoot 'compare-report.ps1')

function ConvertTo-ComparisonArchive($Record, [string]$Experiment) {
    if ($Experiment -cnotmatch '\AP[1-9][0-9]*\z') { throw 'Expected a numbered experiment such as P221.' }
    $null = Get-ComparisonSummary $Record
    if ($Record['archive']) { throw 'Cannot archive an existing archive.' }

    # Project validated evidence into new dictionaries. Local metadata stays with the original run.
    $archive = [ordered]@{
        format=$Record.format; status=$Record.status; archive=$true; experiment=$Experiment
        workload=$Record.workload; scope=$Record.scope; pairs=$Record.pairs; order='recorded'
        sources=[ordered]@{}
    }
    if ($Record.Contains('method')) { $archive.method_key = $Record.method }
    foreach ($arm in 'A','B') {
        $source = $Record.sources[$arm]
        $identity = [ordered]@{ commit=$source.commit; tree=$source.tree }
        if ($source.Contains('staged')) {
            if ($source.staged -isnot [bool]) { throw 'Invalid staged source flag.' }
            $identity.staged = $source.staged
        }
        $identity.binary_sha256 = $source.binary_sha256
        $identity.harness_sha256 = $source.harness_sha256
        $archive.sources[$arm] = $identity
    }
    foreach ($phase in 'warmups','runs') {
        $archive[$phase] = @(foreach ($run in $Record[$phase]) {
            $digest = $run['log_sha256']
            if ($digest -isnot [string]) { throw 'Missing verified worker log digest.' }
            $metrics = [ordered]@{}
            foreach ($key in $run.metrics.psbase.Keys) { $metrics[$key] = $run.metrics[$key].Clone() }
            $entry = [ordered]@{
                arm=$run.arm; binary_sha256=$run.binary_sha256; worker=$digest
                cohort=$run.cohort.Clone(); metrics=$metrics; budgets_met=$run['budgets_met']
            }
            if ($Record.workload -ceq 'Search') {
                $entry.prime_starts = $run.prime_starts
                $entry.prime_returns = $run.prime_returns
            }
            $entry
        })
    }

    # Replay also checks digest syntax and uniqueness across both phases.
    $null = Get-ComparisonSummary $archive
    return $archive
}
