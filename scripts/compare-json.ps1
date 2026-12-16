#requires -Version 7.0
function Test-ComparisonMethod([string]$Name) {
    $Name -cmatch '\A(search|preview|storage|capture|index|ui|build|hash|validation)\.[a-z][a-z0-9]*(-[a-z0-9]+)*\z'
}

# JsonProperty.Name decodes escapes before comparison. Each object has its own key set.
function Assert-ComparisonJsonElement([System.Text.Json.JsonElement]$Element) {
    if ($Element.ValueKind -eq 'Object') {
        $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($property in $Element.EnumerateObject()) {
            if (!$seen.Add($property.Name)) { throw 'Duplicate comparison JSON key.' }
            if ($property.Value.ValueKind -in 'Object','Array') { Assert-ComparisonJsonElement $property.Value }
        }
    } elseif ($Element.ValueKind -eq 'Array') {
        foreach ($child in $Element.EnumerateArray()) {
            if ($child.ValueKind -in 'Object','Array') { Assert-ComparisonJsonElement $child }
        }
    }
}

function Assert-UniqueComparisonJson([string]$Text) {
    $document = [System.Text.Json.JsonDocument]::Parse($Text, [System.Text.Json.JsonDocumentOptions]::new())
    try { Assert-ComparisonJsonElement $document.RootElement }
    finally { $document.Dispose() }
}
