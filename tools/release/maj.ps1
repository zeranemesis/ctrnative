# maj.ps1 : la mise à jour de ctrnative sur PC, installée quand le joueur la valide.
#   maj.ps1 -Version <tag> : lancé caché par le menu à son ouverture. Si la dernière release de zeranemesis/ctrnative
#     est plus récente, son zip est téléchargé, vérifié (taille, SHA-256 donné par GitHub) et décompressé dans
#     maj\<tag>\, puis maj\pret.txt dit son tag. Rien n'est remplacé : le menu montre ses nouveautés
#     (maj\<tag>\ctrnative\nouveautes\<langue>.txt) et demande au joueur.
#   maj.ps1 -Installer -Attendre <pid du menu> : le joueur a validé. Attend la fin du menu et des jeux de ce dossier,
#     remplace ses fichiers par ceux de maj\<tag>\, tous ou aucun, sans rien effacer, puis rouvre le menu.
# Journal : maj.log, à côté.
param([string]$Version, [int]$Attendre = 0, [switch]$Installer)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$dir = $PSScriptRoot
$maj = Join-Path $dir 'maj'
$pret = Join-Path $maj 'pret.txt'
function Noter($texte) { Add-Content -Path (Join-Path $dir 'maj.log') -Value ('{0:yyyy-MM-dd HH:mm:ss} {1}' -f (Get-Date), $texte) -Encoding UTF8 }
try {
  if ($Installer) {
    $tag = (Get-Content -LiteralPath $pret -Encoding UTF8 -TotalCount 1).Trim()
    $source = Join-Path $maj "$tag\ctrnative"
    if (-not (Test-Path -LiteralPath $source)) { throw "$tag pas préparée" }
    if ($Attendre) { Wait-Process -Id $Attendre -ErrorAction SilentlyContinue }
    Get-Process ctrnative_menu, ctrnative -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($dir) } | Wait-Process -ErrorAction SilentlyContinue
    $fichiers = Get-ChildItem -Recurse -File -LiteralPath $source | ForEach-Object { @{ de = $_.FullName; vers = Join-Path $dir $_.FullName.Substring($source.Length + 1) } }
    # tous ou aucun : un fichier encore ouvert, rien n'est remplacé ; le menu le redemandera
    foreach ($f in $fichiers) { if (Test-Path -LiteralPath $f.vers) { ([IO.File]::Open($f.vers, 'Open', 'ReadWrite', 'None')).Close() } }
    foreach ($f in $fichiers) {
      New-Item -ItemType Directory -Force (Split-Path $f.vers) | Out-Null
      Copy-Item -LiteralPath $f.de -Destination $f.vers -Force
    }
    Remove-Item -Recurse -Force -LiteralPath $maj
    Noter "installée à la demande du joueur : $tag"
  } else {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $entetes = @{ 'User-Agent' = 'ctrnative-maj' }
    $derniere = Invoke-RestMethod -Uri 'https://api.github.com/repos/zeranemesis/ctrnative/releases?per_page=10' -Headers $entetes -TimeoutSec 20 |
      ForEach-Object { $_ } | Where-Object { -not $_.draft } | Select-Object -First 1
    # shortcut: tags compared as text (vAAAA.MM.JJ, then .2, .3...), wrong from a tenth release on one day
    if (-not $derniere) { exit 0 }
    if ([string]::CompareOrdinal($derniere.tag_name, $Version) -le 0) { # à jour : une version préparée puis installée à la main, son dossier retiré
      if (Test-Path -LiteralPath $maj) { Remove-Item -Recurse -Force -LiteralPath $maj; Noter "$Version déjà installée : maj retiré" }
      exit 0
    }
    $tag = $derniere.tag_name
    if ((Test-Path -LiteralPath $pret) -and (Get-Content -LiteralPath $pret -Encoding UTF8 -TotalCount 1).Trim() -eq $tag) { exit 0 } # déjà prête
    $zip = $derniere.assets | Where-Object { $_.name -like '*windows*.zip' } | Select-Object -First 1
    if (-not $zip) { Noter "$tag : pas de zip Windows"; exit 0 }
    if (Test-Path -LiteralPath $maj) { Remove-Item -Recurse -Force -LiteralPath $maj } # une version plus ancienne, préparée mais pas installée
    New-Item -ItemType Directory $maj | Out-Null
    $fichier = Join-Path $maj 'maj.zip'
    Invoke-WebRequest -Uri $zip.browser_download_url -OutFile $fichier -Headers $entetes -UseBasicParsing -TimeoutSec 600
    if ((Get-Item -LiteralPath $fichier).Length -ne $zip.size) { throw 'zip incomplet' }
    if ($zip.digest -like 'sha256:*' -and (Get-FileHash -LiteralPath $fichier -Algorithm SHA256).Hash -ne $zip.digest.Substring(7)) { throw 'zip altéré' }
    Expand-Archive -LiteralPath $fichier -DestinationPath (Join-Path $maj $tag)
    Remove-Item -LiteralPath $fichier
    Set-Content -LiteralPath $pret -Value $tag -Encoding UTF8 # en dernier : le menu ne la propose qu'entière
    Noter "prête, en attente du joueur : $Version -> $tag"
  }
} catch {
  Noter "échec ($Version) : $($_.Exception.Message)"
}
if ($Installer) { Start-Process -FilePath (Join-Path $dir 'ctrnative_menu.exe') -WorkingDirectory $dir }
