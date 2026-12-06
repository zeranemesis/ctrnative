# maj.ps1 : la mise à jour automatique de ctrnative sur PC. ctrnative.exe (version publiée, CTRN_VERSION) le lance
# caché au démarrage. Si la dernière release de zeranemesis/ctrnative est plus récente : il télécharge son zip, le
# vérifie (taille, SHA-256 donné par GitHub), attend la fin de l'hôte, puis remplace les fichiers du dossier, tous ou
# aucun. Le lancement suivant prend la nouvelle version. Journal : maj.log, à côté.
param([string]$Version, [int]$Attendre = 0)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$dir = $PSScriptRoot
function Noter($texte) { Add-Content -Path (Join-Path $dir 'maj.log') -Value ('{0:yyyy-MM-dd HH:mm:ss} {1}' -f (Get-Date), $texte) -Encoding UTF8 }
try {
  [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
  $entetes = @{ 'User-Agent' = 'ctrnative-maj' }
  $derniere = Invoke-RestMethod -Uri 'https://api.github.com/repos/zeranemesis/ctrnative/releases?per_page=10' -Headers $entetes -TimeoutSec 20 |
    ForEach-Object { $_ } | Where-Object { -not $_.draft } | Select-Object -First 1
  # shortcut: tags compared as text (vAAAA.MM.JJ, then .2, .3...), wrong from a tenth release on one day
  if (-not $derniere -or [string]::CompareOrdinal($derniere.tag_name, $Version) -le 0) { exit 0 }
  $zip = $derniere.assets | Where-Object { $_.name -like '*windows*.zip' } | Select-Object -First 1
  if (-not $zip) { Noter "$($derniere.tag_name) : pas de zip Windows"; exit 0 }
  $temp = Join-Path ([IO.Path]::GetTempPath()) ('ctrnative-maj-' + $derniere.tag_name)
  if (Test-Path $temp) { Remove-Item -Recurse -Force $temp }
  New-Item -ItemType Directory $temp | Out-Null
  $fichier = Join-Path $temp 'maj.zip'
  Invoke-WebRequest -Uri $zip.browser_download_url -OutFile $fichier -Headers $entetes -UseBasicParsing -TimeoutSec 600
  if ((Get-Item $fichier).Length -ne $zip.size) { throw 'zip incomplet' }
  if ($zip.digest -like 'sha256:*' -and (Get-FileHash $fichier -Algorithm SHA256).Hash -ne $zip.digest.Substring(7)) { throw 'zip altéré' }
  Expand-Archive -Path $fichier -DestinationPath (Join-Path $temp 'x')
  $source = Join-Path $temp 'x\ctrnative'
  if ($Attendre) { Wait-Process -Id $Attendre -ErrorAction SilentlyContinue }
  # the menu of this folder too: it stays open, hidden, while its game runs, and its files would be in use
  Get-Process ctrnative_menu -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($dir) } | Wait-Process -ErrorAction SilentlyContinue
  $fichiers = Get-ChildItem -Recurse -File $source | ForEach-Object { @{ de = $_.FullName; vers = Join-Path $dir $_.FullName.Substring($source.Length + 1) } }
  # tous ou aucun : un fichier encore ouvert (un autre ctrnative lancé), rien n'est remplacé, essayé au prochain lancement
  foreach ($f in $fichiers) { if (Test-Path $f.vers) { ([IO.File]::Open($f.vers, 'Open', 'ReadWrite', 'None')).Close() } }
  foreach ($f in $fichiers) {
    New-Item -ItemType Directory -Force (Split-Path $f.vers) | Out-Null
    Copy-Item -LiteralPath $f.de -Destination $f.vers -Force
  }
  Remove-Item -Recurse -Force $temp
  Noter "mis à jour : $Version -> $($derniere.tag_name)"
} catch {
  Noter "échec ($Version) : $($_.Exception.Message)"
}
