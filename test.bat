@echo off
echo === Crest Test Suite ===
echo.
python -X utf8 -m unittest discover -s test -p "test_*.py"
if errorlevel 1 exit /b 1
python -X utf8 test/run.py
set "TEST_EXIT=%ERRORLEVEL%"
echo.
echo Exit code: %TEST_EXIT%
exit /b %TEST_EXIT%
