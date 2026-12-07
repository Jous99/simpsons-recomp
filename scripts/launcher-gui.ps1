<#
.SYNOPSIS
    The launcher window: build and play the port, choose the resolution and full screen.

.DESCRIPTION
    Opened by launcher.cmd (double-click). Uses WPF, which ships with Windows, so it needs nothing installed.
    The pictures come from your own copy of the game (PS3_GAME\PIC1.PNG, PIC0.PNG and ICON0.PNG); without
    them it draws its own sky. Builds run scripts\launcher.ps1 -Action ... in the background and their output
    shows in the log panel. Settings are kept in data\launcher.json.

    When it opens, it asks GitHub for the latest release (scripts\update.ps1 -Check, in the background); if
    there is a newer one, an Update button appears: it updates this copy and rebuilds the game
    (launcher.ps1 -Action Update), then opens the launcher again.
#>
[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase, System.Windows.Forms

$Root = Split-Path -Parent $PSScriptRoot
$DataDir = Join-Path $Root "data"
$SettingsPath = Join-Path $DataDir "launcher.json"
$Exe = Join-Path $Root "build\Release\simpsons.exe"

# --- Settings ------------------------------------------------------------------------------------
$cfg = [ordered]@{ Game = "game\Simpsons Game, The"; Resolution = "1280x720"; Fullscreen = $false; Volume = 100; Vulkan = $true; Console = $false; CheckUpdates = $true; Jobs = 8 }
if (Test-Path $SettingsPath) {
    try {
        $saved = Get-Content $SettingsPath -Raw | ConvertFrom-Json
        foreach ($k in @($cfg.Keys)) { if ($null -ne $saved.$k) { $cfg[$k] = $saved.$k } }
    } catch { }
}
function Save-Settings {
    New-Item -ItemType Directory -Force $DataDir | Out-Null
    $cfg | ConvertTo-Json | Set-Content -Encoding utf8 $SettingsPath
}
function Get-GamePath {
    if ([IO.Path]::IsPathRooted($cfg.Game)) { return $cfg.Game }
    return Join-Path $Root $cfg.Game
}

# --- Window ----------------------------------------------------------------------------------------
[xml]$xaml = @'
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Title="The Simpsons Game - simpsons-recomp" Width="1120" Height="660" ResizeMode="CanMinimize"
        WindowStartupLocation="CenterScreen" Background="#FFD90F" FontFamily="Segoe UI">
  <Window.Resources>
    <!-- Chunky cartoon buttons: thick dark outline, bright fill, a hard shadow that goes away when pressed. -->
    <Style x:Key="Chunky" TargetType="Button">
      <Setter Property="Background" Value="#FFD90F"/>
      <Setter Property="Foreground" Value="#2B1B0E"/>
      <Setter Property="BorderBrush" Value="#2B1B0E"/>
      <Setter Property="FontFamily" Value="Segoe UI Black"/>
      <Setter Property="FontSize" Value="15"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Margin" Value="0,0,10,10"/>
      <Setter Property="Padding" Value="16,8"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <Grid x:Name="root">
              <Border CornerRadius="16" Background="#2B1B0E" Margin="4,5,-4,-5"/>
              <Border x:Name="face" CornerRadius="16" Background="{TemplateBinding Background}"
                      BorderBrush="{TemplateBinding BorderBrush}" BorderThickness="3" Padding="{TemplateBinding Padding}">
                <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/>
              </Border>
              <Border x:Name="shine" CornerRadius="16" Background="White" Opacity="0" Margin="3" IsHitTestVisible="False"/>
            </Grid>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True">
                <Setter TargetName="shine" Property="Opacity" Value="0.35"/>
              </Trigger>
              <Trigger Property="IsPressed" Value="True">
                <Setter TargetName="root" Property="RenderTransform">
                  <Setter.Value><TranslateTransform X="3" Y="4"/></Setter.Value>
                </Setter>
              </Trigger>
              <Trigger Property="IsEnabled" Value="False">
                <Setter TargetName="root" Property="Opacity" Value="0.45"/>
              </Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>
    <Style x:Key="Label" TargetType="TextBlock">
      <Setter Property="FontFamily" Value="Segoe UI Black"/>
      <Setter Property="FontSize" Value="14"/>
      <Setter Property="Foreground" Value="#2B1B0E"/>
      <Setter Property="Margin" Value="0,10,0,4"/>
    </Style>
    <Style TargetType="CheckBox">
      <Setter Property="FontSize" Value="14"/>
      <Setter Property="FontWeight" Value="SemiBold"/>
      <Setter Property="Foreground" Value="#2B1B0E"/>
      <Setter Property="Margin" Value="0,8,0,0"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="VerticalContentAlignment" Value="Center"/>
    </Style>
  </Window.Resources>

  <Grid>
    <!-- Background: the game's own artwork, or a sky with clouds. -->
    <Canvas x:Name="Sky" ClipToBounds="True">
      <Canvas.Background>
        <LinearGradientBrush StartPoint="0,0" EndPoint="0,1">
          <GradientStop Color="#3D9BE9" Offset="0"/>
          <GradientStop Color="#8FD3FF" Offset="1"/>
        </LinearGradientBrush>
      </Canvas.Background>
    </Canvas>
    <Image x:Name="Backdrop" Stretch="UniformToFill" HorizontalAlignment="Center" VerticalAlignment="Center"/>
    <Rectangle>
      <Rectangle.Fill>
        <LinearGradientBrush StartPoint="0,0" EndPoint="0,1">
          <GradientStop Color="#00000000" Offset="0.55"/>
          <GradientStop Color="#99000000" Offset="1"/>
        </LinearGradientBrush>
      </Rectangle.Fill>
    </Rectangle>

    <!-- Title -->
    <Image x:Name="Logo" Width="430" HorizontalAlignment="Left" VerticalAlignment="Top" Margin="26,14,0,0"/>
    <StackPanel x:Name="TitleText" HorizontalAlignment="Left" VerticalAlignment="Top" Margin="34,26,0,0" Visibility="Collapsed">
      <TextBlock Text="THE SIMPSONS" FontFamily="Segoe UI Black" FontSize="54" Foreground="#FFD90F">
        <TextBlock.Effect><DropShadowEffect Color="#2B1B0E" BlurRadius="0" ShadowDepth="5" Direction="-45"/></TextBlock.Effect>
      </TextBlock>
      <TextBlock Text="GAME" FontFamily="Segoe UI Black" FontSize="40" Foreground="#F26A2E" Margin="6,-12,0,0">
        <TextBlock.Effect><DropShadowEffect Color="#2B1B0E" BlurRadius="0" ShadowDepth="4" Direction="-45"/></TextBlock.Effect>
      </TextBlock>
    </StackPanel>
    <Border HorizontalAlignment="Left" VerticalAlignment="Top" Margin="40,234,0,0" Background="#2B1B0E" CornerRadius="10" Padding="12,4">
      <TextBlock Text="STATIC RECOMPILATION FOR PC" FontFamily="Segoe UI Black" FontSize="13" Foreground="#FFD90F"/>
    </Border>

    <!-- Settings card -->
    <Border HorizontalAlignment="Right" VerticalAlignment="Top" Width="360" Margin="0,22,26,0"
            Background="#F2FFFDF5" BorderBrush="#2B1B0E" BorderThickness="4" CornerRadius="22" Padding="22,14,22,18">
      <Border.Effect><DropShadowEffect Color="#2B1B0E" BlurRadius="0" ShadowDepth="7" Direction="-45" Opacity="0.85"/></Border.Effect>
      <StackPanel>
        <DockPanel>
          <Image x:Name="Icon" Width="88" Height="48" Stretch="UniformToFill" DockPanel.Dock="Right"/>
          <TextBlock Text="SETTINGS" FontFamily="Segoe UI Black" FontSize="24" Foreground="#F26A2E" VerticalAlignment="Center"/>
        </DockPanel>
        <TextBlock Style="{StaticResource Label}" Text="Resolution"/>
        <ComboBox x:Name="Resolution" FontSize="14" Height="30" VerticalContentAlignment="Center"/>
        <CheckBox x:Name="Fullscreen" Content="Full screen (Alt+Enter switches in game)"/>
        <TextBlock Style="{StaticResource Label}" Text="Sound volume"/>
        <DockPanel>
          <TextBlock x:Name="VolumeText" DockPanel.Dock="Right" Width="54" TextAlignment="Right" FontFamily="Segoe UI Black"
                     FontSize="14" Foreground="#2B1B0E" VerticalAlignment="Center"/>
          <Slider x:Name="Volume" Minimum="0" Maximum="100" TickFrequency="5" IsSnapToTickEnabled="True" VerticalAlignment="Center"/>
        </DockPanel>
        <CheckBox x:Name="Vulkan" Content="Vulkan renderer (off: plain picture, no 3D)"/>
        <CheckBox x:Name="ShowConsole" Content="Show the game's log console"/>
        <CheckBox x:Name="CheckUpdates" Content="Check for updates when the launcher opens"/>
        <TextBlock Style="{StaticResource Label}" Text="Game folder (the one holding PS3_GAME)"/>
        <DockPanel>
          <Button x:Name="Browse" Style="{StaticResource Chunky}" Content="..." DockPanel.Dock="Right" Padding="10,2" Margin="8,0,4,0" FontSize="13"/>
          <TextBox x:Name="GameFolder" FontSize="13" Height="30" VerticalContentAlignment="Center"/>
        </DockPanel>
        <TextBlock x:Name="GameState" FontSize="12" Margin="0,6,0,0" TextWrapping="Wrap"/>
      </StackPanel>
    </Border>

    <!-- Actions -->
    <StackPanel VerticalAlignment="Bottom" Margin="26,0,26,56">
      <WrapPanel>
        <Button x:Name="Play" Style="{StaticResource Chunky}" FontSize="40" Padding="44,6" Margin="0,0,22,10" Background="#FFD90F">
          <TextBlock x:Name="PlayText" Text="PLAY!"/>
        </Button>
        <WrapPanel VerticalAlignment="Center" MaxWidth="760">
          <Button x:Name="BuildPlay" Style="{StaticResource Chunky}" Content="Build + play" Background="#7ED957"/>
          <Button x:Name="Build" Style="{StaticResource Chunky}" Content="Build" Background="#8FD3FF"/>
          <Button x:Name="Recompile" Style="{StaticResource Chunky}" Content="Recompile EBOOT" Background="#8FD3FF"/>
          <Button x:Name="Setup" Style="{StaticResource Chunky}" Content="First-time setup" Background="#F7A1C4"/>
          <Button x:Name="Saves" Style="{StaticResource Chunky}" Content="Saves" Background="#FFFFFF"/>
          <Button x:Name="LogToggle" Style="{StaticResource Chunky}" Content="Log" Background="#FFFFFF"/>
          <Button x:Name="Update" Style="{StaticResource Chunky}" Content="Update" Background="#F26A2E" Visibility="Collapsed"/>
        </WrapPanel>
      </WrapPanel>
    </StackPanel>

    <!-- Log panel -->
    <Border x:Name="LogPanel" VerticalAlignment="Bottom" Height="236" Margin="26,0,412,150" Visibility="Collapsed"
            Background="#EE1E1408" BorderBrush="#FFD90F" BorderThickness="3" CornerRadius="14" Padding="8">
      <TextBox x:Name="Log" Background="Transparent" Foreground="#F5F0DC" BorderThickness="0" FontFamily="Consolas"
               FontSize="12" IsReadOnly="True" VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Auto"
               TextWrapping="NoWrap"/>
    </Border>

    <!-- Status bar -->
    <Border VerticalAlignment="Bottom" Height="40" Background="#2B1B0E">
      <DockPanel Margin="18,0">
        <ProgressBar x:Name="Busy" DockPanel.Dock="Right" Width="180" Height="12" IsIndeterminate="True"
                     Visibility="Hidden" Foreground="#FFD90F" Background="#4A3520" BorderThickness="0"/>
        <TextBlock x:Name="Status" Foreground="#FFD90F" FontFamily="Segoe UI Black" FontSize="15" VerticalAlignment="Center"/>
      </DockPanel>
    </Border>
  </Grid>
</Window>
'@

$window = [Windows.Markup.XamlReader]::Load((New-Object System.Xml.XmlNodeReader $xaml))
$ui = @{}
foreach ($name in "Sky", "Backdrop", "Logo", "TitleText", "Icon", "Resolution", "Fullscreen", "Volume", "VolumeText", "Vulkan", "ShowConsole", "CheckUpdates", "Update",
                  "GameFolder", "Browse", "GameState", "Play", "PlayText", "BuildPlay", "Build", "Recompile", "Setup",
                  "Saves", "LogToggle", "LogPanel", "Log", "Busy", "Status") {
    $ui[$name] = $window.FindName($name)
}

# --- Pictures ------------------------------------------------------------------------------------
function Get-Picture([string]$File) {
    $path = Join-Path (Get-GamePath) "PS3_GAME\$File"
    if (-not (Test-Path -LiteralPath $path)) { return $null }
    $bmp = New-Object Windows.Media.Imaging.BitmapImage
    $bmp.BeginInit()
    $bmp.CacheOption = [Windows.Media.Imaging.BitmapCacheOption]::OnLoad  # do not keep the file open
    $bmp.UriSource = New-Object Uri $path
    $bmp.EndInit()
    return $bmp
}

function Add-Clouds {
    $rand = New-Object Random 7
    foreach ($c in @(@(80, 330), @(380, 280), @(620, 380), @(860, 250), @(230, 450), @(980, 420))) {
        $scale = 0.7 + $rand.NextDouble() * 0.6
        foreach ($puff in @(@(0, 20, 70, 44), @(40, 0, 80, 64), @(95, 14, 70, 50), @(30, 28, 110, 40))) {
            $e = New-Object Windows.Shapes.Ellipse
            $e.Width = $puff[2] * $scale; $e.Height = $puff[3] * $scale
            $e.Fill = [Windows.Media.Brushes]::White
            [Windows.Controls.Canvas]::SetLeft($e, $c[0] + $puff[0] * $scale)
            [Windows.Controls.Canvas]::SetTop($e, $c[1] + $puff[1] * $scale)
            [void]$ui.Sky.Children.Add($e)
        }
    }
}

function Update-Pictures {
    $bg = Get-Picture "PIC1.PNG"
    $ui.Backdrop.Source = $bg
    $logo = Get-Picture "PIC0.PNG"
    if ($logo -and $logo.PixelWidth -ge 1000 -and $logo.PixelHeight -ge 560) {
        # PIC0 is 1000x560 with the logo in its lower middle.
        $ui.Logo.Source = New-Object Windows.Media.Imaging.CroppedBitmap $logo, (New-Object Windows.Int32Rect 215, 285, 580, 275)
        $ui.TitleText.Visibility = "Collapsed"
    } else {
        $ui.Logo.Source = $null
        $ui.TitleText.Visibility = "Visible"
    }
    $icon = Get-Picture "ICON0.PNG"
    $ui.Icon.Source = $icon
    if ($icon) { $window.Icon = $icon }
}

# --- Settings controls -----------------------------------------------------------------------------
function Get-DesktopSize {
    try {
        $v = Get-CimInstance Win32_VideoController | Where-Object CurrentHorizontalResolution | Select-Object -First 1
        if ($v) { return "$($v.CurrentHorizontalResolution)x$($v.CurrentVerticalResolution)" }
    } catch { }
    return $null
}
$desktop = Get-DesktopSize
$sizes = [System.Collections.Generic.List[string]]::new()
foreach ($s in "1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160") { $sizes.Add($s) }
if ($desktop -and -not $sizes.Contains($desktop)) { $sizes.Add($desktop) }
foreach ($s in $sizes) {
    $label = $s
    if ($s -eq $desktop) { $label = "$s (your screen)" }
    $item = New-Object Windows.Controls.ComboBoxItem
    $item.Content = $label
    $item.Tag = $s
    [void]$ui.Resolution.Items.Add($item)
    if ($s -eq $cfg.Resolution) { $ui.Resolution.SelectedItem = $item }
}
if ($ui.Resolution.SelectedIndex -lt 0) { $ui.Resolution.SelectedIndex = 0 }
$ui.Fullscreen.IsChecked = [bool]$cfg.Fullscreen
$ui.Volume.Value = [Math]::Max(0, [Math]::Min(100, [int]$cfg.Volume))
function Update-VolumeText {
    $v = [int]$ui.Volume.Value
    $ui.VolumeText.Text = if ($v -eq 0) { "Mute" } else { "$v %" }
}
Update-VolumeText
$ui.Vulkan.IsChecked = [bool]$cfg.Vulkan
$ui.ShowConsole.IsChecked = [bool]$cfg.Console
$ui.CheckUpdates.IsChecked = [bool]$cfg.CheckUpdates
$ui.GameFolder.Text = $cfg.Game

function Read-Controls {
    $cfg.Resolution = $ui.Resolution.SelectedItem.Tag
    $cfg.Fullscreen = [bool]$ui.Fullscreen.IsChecked
    $cfg.Volume = [int]$ui.Volume.Value
    $cfg.Vulkan = [bool]$ui.Vulkan.IsChecked
    $cfg.Console = [bool]$ui.ShowConsole.IsChecked
    $cfg.CheckUpdates = [bool]$ui.CheckUpdates.IsChecked
    $cfg.Game = $ui.GameFolder.Text.Trim()
    Save-Settings
}

function Update-GameState {
    $game = Get-GamePath
    $hasGame = Test-Path -LiteralPath (Join-Path $game "PS3_GAME")
    $hasElf = Test-Path -LiteralPath (Join-Path $game "PS3_GAME\USRDIR\EBOOT.elf")
    $hasGen = Test-Path (Join-Path $Root "generated\function_table.cpp")
    $hasExe = Test-Path $Exe
    if (-not $hasGame) { $msg = "No PS3_GAME folder there."; $color = "#C62828" }
    elseif (-not $hasElf) { $msg = "PS3_GAME found, but no decrypted USRDIR\EBOOT.elf (see the README)."; $color = "#C62828" }
    elseif (-not $hasGen) { $msg = "Game found. Not recompiled yet: click First-time setup."; $color = "#E65100" }
    elseif (-not $hasExe) { $msg = "Recompiled, not built yet: click Build."; $color = "#E65100" }
    else { $msg = "Ready to play."; $color = "#2E7D32" }
    $ui.GameState.Text = $msg
    $ui.GameState.Foreground = Get-Brush $color
    return @{ Game = $hasGame; Elf = $hasElf; Generated = $hasGen; Exe = $hasExe }
}

function Get-Brush([string]$Color) { return (New-Object Windows.Media.BrushConverter).ConvertFromString($Color) }

# --- Background jobs (builds) and the game ------------------------------------------------------
$script:job = $null        # @{ Process; Log; Offset; Title; Then }
$script:game = $null       # the running game (or the cmd.exe that runs it)
$script:tail = $null       # @{ Path; Offset } of the game's log when it runs without a console

function Set-Status([string]$Text) { $ui.Status.Text = $Text }

function Add-Log([string]$Text) {
    if (-not $Text) { return }
    $ui.Log.AppendText($Text)
    if ($ui.Log.Text.Length -gt 400000) { $ui.Log.Text = $ui.Log.Text.Substring($ui.Log.Text.Length - 300000) }
    $ui.Log.ScrollToEnd()
}

function Read-NewText([hashtable]$Tail) {
    if (-not (Test-Path -LiteralPath $Tail.Path)) { return "" }
    try {
        $fs = New-Object IO.FileStream $Tail.Path, ([IO.FileMode]::Open), ([IO.FileAccess]::Read), ([IO.FileShare]::ReadWrite)
        try {
            if ($fs.Length -le $Tail.Offset) { return "" }
            [void]$fs.Seek($Tail.Offset, [IO.SeekOrigin]::Begin)
            $buf = New-Object byte[] ($fs.Length - $Tail.Offset)
            $n = $fs.Read($buf, 0, $buf.Length)
            $Tail.Offset += $n
            return [Text.Encoding]::Default.GetString($buf, 0, $n).Replace("`r`n", "`n").Replace("`n", "`r`n")
        } finally { $fs.Dispose() }
    } catch { return "" }
}

function Update-Buttons {
    $busy = $null -ne $script:job
    $running = $null -ne $script:game
    $state = Update-GameState
    foreach ($b in "BuildPlay", "Build", "Recompile", "Setup") { $ui[$b].IsEnabled = -not $busy -and -not $running }
    $ui.Play.IsEnabled = -not $busy -and ($running -or ($state.Exe -and $state.Game))
    if ($running) { $ui.PlayText.Text = "STOP"; $ui.Play.Background = Get-Brush "#F26A2E" }
    else { $ui.PlayText.Text = "PLAY!"; $ui.Play.Background = Get-Brush "#FFD90F" }
    $ui.Busy.Visibility = if ($busy) { "Visible" } else { "Hidden" }
    $ui.Browse.IsEnabled = -not $busy
    $ui.Update.IsEnabled = -not $busy -and -not $running
    $ui.GameFolder.IsEnabled = -not $busy
}

function Start-Task([string]$Action, [string]$Title, [scriptblock]$Then) {
    Read-Controls
    New-Item -ItemType Directory -Force $DataDir | Out-Null
    $log = Join-Path $DataDir "launcher-$($Action.ToLower()).log"
    Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue
    $script_ = Join-Path $PSScriptRoot "launcher.ps1"
    $inner = "`"powershell.exe`" -NoProfile -ExecutionPolicy Bypass -File `"$script_`" -Action $Action -Game `"$(Get-GamePath)`" -Jobs $($cfg.Jobs) > `"$log`" 2>&1"
    $psi = New-Object Diagnostics.ProcessStartInfo "cmd.exe", "/s /c `"$inner`""
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.WorkingDirectory = $Root
    $ui.Log.Clear()
    $ui.LogPanel.Visibility = "Visible"
    Add-Log "> $Title`r`n"
    $script:job = @{ Process = [Diagnostics.Process]::Start($psi); Tail = @{ Path = $log; Offset = 0 }; Title = $Title; Then = $Then }
    Set-Status "Mmm... $($Title.ToLower())..."
    Update-Buttons
}

function Start-Game {
    Read-Controls
    $state = Update-GameState
    if (-not $state.Exe) { Set-Status "D'oh! The game is not built yet."; return }
    $argList = @("`"$(Get-GamePath)`"", "--resolution", $cfg.Resolution)
    if ($cfg.Fullscreen) { $argList += "--fullscreen" }
    if (-not $cfg.Vulkan) { $argList += "--no-vulkan" }
    if ([int]$cfg.Volume -le 0) { $argList += "--no-audio" }
    elseif ([int]$cfg.Volume -lt 100) { $argList += @("--volume", "$([int]$cfg.Volume)") }
    $psi = $null
    if ($cfg.Console) {
        $psi = New-Object Diagnostics.ProcessStartInfo $Exe, ($argList -join " ")
        $psi.UseShellExecute = $false
        $script:tail = $null
    } else {
        $log = Join-Path $DataDir "last-run.log"
        Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue
        $inner = "`"$Exe`" $($argList -join ' ') > `"$log`" 2>&1"
        $psi = New-Object Diagnostics.ProcessStartInfo "cmd.exe", "/s /c `"$inner`""
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $script:tail = @{ Path = $log; Offset = 0 }
        $ui.Log.Clear()
    }
    $psi.WorkingDirectory = $Root
    $script:game = [Diagnostics.Process]::Start($psi)
    $mode = if ($cfg.Fullscreen) { "full screen" } else { "a window" }
    Set-Status "Woo-hoo! Playing at $($cfg.Resolution) in $mode."
    Update-Buttons
}

# --- Updates ---------------------------------------------------------------------------------------
$script:check = $null      # @{ Process; Json } of the background update check
$script:latest = $null     # the check's result when a newer release exists

function Start-UpdateCheck {
    if ($script:check) { return }
    $dir = Join-Path $DataDir "update"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $json = Join-Path $dir "check.json"
    Remove-Item -LiteralPath $json -ErrorAction SilentlyContinue
    $args_ = "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $PSScriptRoot 'update.ps1')`" -Check -Json `"$json`""
    $psi = New-Object Diagnostics.ProcessStartInfo "powershell.exe", $args_
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $script:check = @{ Process = [Diagnostics.Process]::Start($psi); Json = $json }
}

function Complete-UpdateCheck {
    $json = $script:check.Json
    $script:check = $null
    if (-not (Test-Path -LiteralPath $json)) { return }
    try { $r = Get-Content -Raw -LiteralPath $json | ConvertFrom-Json } catch { return }
    if ($r.error) { Add-Log "Update check: $($r.error)`r`n"; return }  # offline, for example: say nothing else
    if ($r.newer) {
        $script:latest = $r
        $ui.Update.Content = "Update to $($r.latest)"
        $ui.Update.Visibility = "Visible"
        if (-not $script:job -and -not $script:game) { Set-Status "Ay caramba! Version $($r.latest) is out: click Update." }
    }
}

function Start-Update {
    if (-not $script:latest) { return }
    $from = if ($script:latest.local) { $script:latest.local } else { "this version" }
    $answer = [Windows.MessageBox]::Show($window,
        "Update from $from to $($script:latest.latest)?`n`nYour game files, saves and settings are kept. The tools and the game are rebuilt afterwards, which takes several minutes. The launcher opens again when it is done.",
        "Update", "OKCancel", "Question")
    if ($answer -ne "OK") { return }
    $ui.LogPanel.Visibility = "Visible"
    Start-Task "Update" "Updating" {
        Start-Process -FilePath (Join-Path $Root "launcher.cmd") -WorkingDirectory $Root -WindowStyle Hidden
        $window.Close()
    }
}

function Stop-Game {
    if ($script:game -and -not $script:game.HasExited) {
        & taskkill.exe /F /T /PID $script:game.Id | Out-Null
    }
}

$timer = New-Object Windows.Threading.DispatcherTimer
$timer.Interval = [TimeSpan]::FromMilliseconds(250)
$timer.Add_Tick({
    if ($script:job) {
        Add-Log (Read-NewText $script:job.Tail)
        if ($script:job.Process.HasExited) {
            Add-Log (Read-NewText $script:job.Tail)
            $ok = $script:job.Process.ExitCode -eq 0
            $then = $script:job.Then
            $title = $script:job.Title
            $script:job = $null
            if ($ok) {
                Set-Status "Woo-hoo! $title finished."
                Update-Buttons
                if ($then) { & $then }
            } else {
                Set-Status "D'oh! $title failed: see the log."
                $ui.LogPanel.Visibility = "Visible"
                Update-Buttons
            }
        }
    }
    if ($script:check -and $script:check.Process.HasExited) { Complete-UpdateCheck }
    if ($script:tail) { Add-Log (Read-NewText $script:tail) }
    if ($script:game -and $script:game.HasExited) {
        if ($script:tail) { Add-Log (Read-NewText $script:tail) }
        $code = $script:game.ExitCode
        $script:game = $null
        if ($code -eq 0) { Set-Status "The game has closed. Excellent..." }
        else { Set-Status "D'oh! The game stopped (code $code): see the log."; $ui.LogPanel.Visibility = "Visible" }
        Update-Buttons
    }
})

# --- Events ----------------------------------------------------------------------------------------
$ui.Play.Add_Click({ if ($script:game) { Stop-Game } else { Start-Game } })
$ui.BuildPlay.Add_Click({ Start-Task "Build" "Building" { Start-Game } })
$ui.Build.Add_Click({ Start-Task "Build" "Building" $null })
$ui.Recompile.Add_Click({ Start-Task "Recompile" "Recompiling the EBOOT" $null })
$ui.Setup.Add_Click({
    $answer = [Windows.MessageBox]::Show($window,
        "This builds the tools, recompiles your EBOOT.elf and builds the game. It takes several minutes.`n`nGo ahead?",
        "First-time setup", "OKCancel", "Question")
    if ($answer -eq "OK") { Start-Task "Setup" "Setting up" $null }
})
$ui.Saves.Add_Click({
    $saves = Join-Path $DataDir "dev_hdd0\home\00000001\savedata"
    New-Item -ItemType Directory -Force $saves | Out-Null
    Start-Process explorer.exe $saves
})
$ui.Update.Add_Click({ Start-Update })
$ui.CheckUpdates.Add_Click({ Read-Controls; if ($cfg.CheckUpdates) { Start-UpdateCheck } })
$ui.LogToggle.Add_Click({
    $ui.LogPanel.Visibility = if ($ui.LogPanel.Visibility -eq "Visible") { "Collapsed" } else { "Visible" }
})
$ui.Browse.Add_Click({
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = "The folder that holds PS3_GAME"
    $dlg.SelectedPath = Get-GamePath
    if ($dlg.ShowDialog() -eq "OK") {
        $ui.GameFolder.Text = $dlg.SelectedPath
        Read-Controls
        Update-Pictures
        Update-Buttons
    }
})
$ui.GameFolder.Add_LostFocus({ Read-Controls; Update-Pictures; Update-Buttons })
foreach ($c in "Fullscreen", "Vulkan", "ShowConsole") { $ui[$c].Add_Click({ Read-Controls }) }
$ui.Resolution.Add_SelectionChanged({ Read-Controls })
$ui.Volume.Add_ValueChanged({ Update-VolumeText })
$ui.Volume.Add_LostMouseCapture({ Read-Controls })
$window.Add_Closing({
    Read-Controls
    if ($script:job -and -not $script:job.Process.HasExited) { & taskkill.exe /F /T /PID $script:job.Process.Id | Out-Null }
})

# --- Go ----------------------------------------------------------------------------------------------
Add-Clouds
Update-Pictures
Update-Buttons
Set-Status "Welcome to Springfield!"
$timer.Start()
if ($cfg.CheckUpdates -and -not $env:SIMPSONS_LAUNCHER_SNAPSHOT) { Start-UpdateCheck }
if ($env:SIMPSONS_LAUNCHER_SNAPSHOT) {
    # For checking the layout: save the window's picture as a PNG and close.
    $window.Add_ContentRendered({
        $content = $window.Content
        $bmp = New-Object Windows.Media.Imaging.RenderTargetBitmap ([int]$content.ActualWidth), ([int]$content.ActualHeight), 96, 96, ([Windows.Media.PixelFormats]::Pbgra32)
        $bmp.Render($content)
        $png = New-Object Windows.Media.Imaging.PngBitmapEncoder
        $png.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($bmp))
        $fs = [IO.File]::Create($env:SIMPSONS_LAUNCHER_SNAPSHOT)
        try { $png.Save($fs) } finally { $fs.Dispose() }
        $window.Close()
    })
}
[void]$window.ShowDialog()
