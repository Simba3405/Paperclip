Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$ErrorActionPreference = "Stop"

$resultFile = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'UserData\captcha_result.txt')
Remove-Item $resultFile -Force -ErrorAction SilentlyContinue

# random 4-char captcha, keep away from ambiguous chars
$chars = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ"
$rnd = New-Object System.Random
$code = -join (1..4 | ForEach-Object { $chars[$rnd.Next($chars.Length)] })

$form = New-Object System.Windows.Forms.Form
$form.Text = "Paperclip Captcha Test"
$form.Size = New-Object System.Drawing.Size(720, 480)
$form.StartPosition = "Manual"
$form.Location = New-Object System.Drawing.Point(150, 120)
$form.TopMost = $true

$label = New-Object System.Windows.Forms.Label
$label.Text = "请输入验证码后点击验证："
$label.Location = New-Object System.Drawing.Point(30, 20)
$label.AutoSize = $true
$label.Font = New-Object System.Drawing.Font("Microsoft YaHei", 14)
$form.Controls.Add($label)

$pic = New-Object System.Windows.Forms.PictureBox
$pic.Location = New-Object System.Drawing.Point(30, 70)
$pic.Size = New-Object System.Drawing.Size(640, 200)
$pic.BorderStyle = "FixedSingle"
$pic.AccessibleName = "验证码图片"
$bmp = New-Object System.Drawing.Bitmap 640, 200
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.Clear([System.Drawing.Color]::FromArgb(235, 235, 240))
for ($i = 0; $i -lt 260; $i++) {
  $c = [System.Drawing.Color]::FromArgb($rnd.Next(120, 220), $rnd.Next(120, 220), $rnd.Next(120, 220))
  $p = New-Object System.Drawing.Pen $c, 1
  $g.DrawLine($p, $rnd.Next(640), $rnd.Next(200), $rnd.Next(640), $rnd.Next(200))
  $p.Dispose()
}
$f = New-Object System.Drawing.Font("Consolas", 84, [System.Drawing.FontStyle]::Bold)
for ($i = 0; $i -lt $code.Length; $i++) {
  $col = [System.Drawing.Color]::FromArgb($rnd.Next(20, 110), $rnd.Next(20, 110), $rnd.Next(20, 110))
  $g.DrawString($code[$i], $f, (New-Object System.Drawing.SolidBrush $col), (60 + $i * 145), (40 + $rnd.Next(-12, 12)))
}
$g.Dispose()
$pic.Image = $bmp
$form.Controls.Add($pic)

$box = New-Object System.Windows.Forms.TextBox
$box.Location = New-Object System.Drawing.Point(30, 300)
$box.Size = New-Object System.Drawing.Size(320, 36)
$box.Font = New-Object System.Drawing.Font("Consolas", 18)
$box.AccessibleName = "验证码输入框"
$form.Controls.Add($box)

$btn = New-Object System.Windows.Forms.Button
$btn.Text = "验证"
$btn.Location = New-Object System.Drawing.Point(380, 298)
$btn.Size = New-Object System.Drawing.Size(140, 42)
$btn.Font = New-Object System.Drawing.Font("Microsoft YaHei", 14)
$btn.AccessibleName = "验证按钮"
$form.Controls.Add($btn)

$info = New-Object System.Windows.Forms.Label
$info.Text = "（输入验证码后点验证）"
$info.Location = New-Object System.Drawing.Point(30, 370)
$info.AutoSize = $true
$info.Font = New-Object System.Drawing.Font("Microsoft YaHei", 11)
$form.Controls.Add($info)

$btn.Add_Click({
  $input = $box.Text.Trim()
  if ($input -eq $code) {
    "OK:$code" | Out-File -FilePath $resultFile -Encoding UTF8
    $info.Text = "验证成功！"
  } else {
    "FAIL:input=$input expected=$code" | Out-File -FilePath $resultFile -Encoding UTF8
    $info.Text = "验证失败"
  }
  $timer = New-Object System.Windows.Forms.Timer
  $timer.Interval = 2500
  $timer.Add_Tick({ $timer.Stop(); $form.Close() })
  $timer.Start()
})

$form.Add_Shown({ $form.Activate(); $box.Focus() })
[System.Windows.Forms.Application]::Run($form)
