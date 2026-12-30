@echo off
setlocal enabledelayedexpansion
pushd "%~dp0"
set "JAVA_HOME=C:\Program Files\Microsoft\jdk-17.0.21.103-hotspot"
set "JDK=%JAVA_HOME%\bin"
set "PATH=%JDK%;%PATH%"
set "SDK=%LOCALAPPDATA%\Android\Sdk"
set "BT=%SDK%\build-tools\35.0.0"
set "PLAT=%SDK%\platforms\android-35\android.jar"
set "OUT=build"

if exist "%OUT%" rmdir /s /q "%OUT%"
mkdir "%OUT%\gen" "%OUT%\classes" "%OUT%\dex"

"%BT%\aapt2.exe" compile --dir res -o "%OUT%\res_flat.zip"
if errorlevel 1 (popd & exit /b 1)

"%BT%\aapt2.exe" link -I "%PLAT%" --manifest AndroidManifest.xml -R "%OUT%\res_flat.zip" --auto-add-overlay --java "%OUT%\gen" -o "%OUT%\base.apk"
if errorlevel 1 (popd & exit /b 1)

"%JDK%\javac.exe" --release 11 -encoding UTF-8 -classpath "%PLAT%" -d "%OUT%\classes" "%OUT%\gen\com\nexusflow\companion\R.java" src\com\nexusflow\companion\BridgeCore.java src\com\nexusflow\companion\WifiBridgeService.java src\com\nexusflow\companion\NotificationCatcherService.java src\com\nexusflow\companion\MainActivity.java
if errorlevel 1 (popd & exit /b 1)

set "CLIST="
for /r "%OUT%\classes" %%F in (*.class) do set "CLIST=!CLIST! "%%F""

"%JDK%\java.exe" -cp "%BT%\lib\d8.jar" com.android.tools.r8.D8 --min-api 26 --lib "%PLAT%" --output "%OUT%\dex" !CLIST!
if errorlevel 1 (popd & exit /b 1)

powershell -NoProfile -Command "Add-Type -AssemblyName System.IO.Compression.FileSystem; $zip=[System.IO.Compression.ZipFile]::Open('%OUT%\base.apk','Update'); [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip,'%OUT%\dex\classes.dex','classes.dex')|Out-Null; $zip.Dispose()"
if errorlevel 1 (popd & exit /b 1)

"%BT%\zipalign.exe" -f 4 "%OUT%\base.apk" "%OUT%\aligned.apk"
if errorlevel 1 (popd & exit /b 1)

if not exist debug.keystore (
    "%JDK%\keytool.exe" -genkeypair -v -keystore debug.keystore -alias nexus -keyalg RSA -keysize 2048 -validity 10000 -storepass android -keypass android -dname "CN=NexusFlow,O=NexusFlow,C=RU"
    if errorlevel 1 (popd & exit /b 1)
)

"%JDK%\java.exe" -jar "%BT%\lib\apksigner.jar" sign --ks debug.keystore --ks-pass pass:android --key-pass pass:android --out "%OUT%\NexusFlowCompanion.apk" "%OUT%\aligned.apk"
if errorlevel 1 (popd & exit /b 1)

"%JDK%\java.exe" -jar "%BT%\lib\apksigner.jar" verify --verbose "%OUT%\NexusFlowCompanion.apk"
if errorlevel 1 (popd & exit /b 1)

copy /y "%OUT%\NexusFlowCompanion.apk" "%USERPROFILE%\Desktop\NexusFlowCompanion.apk" >nul
popd
echo APK_BUILD_OK
