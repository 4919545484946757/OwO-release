# Check names only; the source archive may still carry the opt-in Stanza
# adapter, worker script and test fixtures. These are binary payload checks.
function Assert-OwOReleaseHasNoStanzaPayload {
    param([Parameter(Mandatory)][AllowEmptyCollection()][string[]]$Paths)

    foreach ($path in $Paths) {
        $normalized = $path.Replace('\', '/')
        if ($normalized -match '(?:^|/)(?:stanza|torch|pytorch|torchgen|functorch)(?:[._/-]|$)' -or
            $normalized -match '(?:^|/)(?:lib)?python[\d.]*w?\.(?:exe|dll|pyd|so|dylib|zip)$' -or
            $normalized -match '(?:^|/)(?:pyvenv\.cfg|(?:lib)?c10(?:_[^/]*)?\.dll)$' -or
            $normalized -match '\.(?:pt|pth|whl)$') {
            throw "Experimental Stanza/Python/PyTorch payload is not allowed in the OwO binary release: $normalized"
        }
    }
}
