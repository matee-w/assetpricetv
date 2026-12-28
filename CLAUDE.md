# กฎการทำงาน: โค้ดอยู่บนคลาวด์ build บนเครื่อง local

GitHub เป็นที่เก็บโค้ดหลัก โฟลเดอร์ใน cloud session กับโฟลเดอร์บนเครื่อง local เป็นคนละชุด และไม่ sync กันเอง

## คำสั่งของโปรเจกต์

- Build: `pio run` (ต้องมี PlatformIO: `pip install platformio`) ผลลัพธ์อยู่ที่ `.pio/build/assetpricetv/firmware.bin`
- Test: `sh test/tls13/run.sh <โฟลเดอร์ซอร์ส BearSSL> <prefix ของ OpenSSL 3+>`
- ห้ามแฟลชหรืออัปเดต OTA ลงอุปกรณ์ ถ้าผู้ใช้ไม่ได้สั่ง
- ห้าม commit `proto/wpa3-rtos/main/secrets.h` และ `sdkconfig.*.local`

## ขั้นตอนเมื่อทำงานจาก cloud session

1. แก้โค้ดใน cloud session เท่านั้น ไม่แก้ในโฟลเดอร์บนเครื่อง local
2. commit แล้ว push ขึ้น branch ของงานนั้น ไม่ push ตรงเข้า `main`
3. ในโฟลเดอร์ local รัน `git status` ก่อน ถ้ามีงานค้างที่ยังไม่ commit ให้หยุดถามผู้ใช้ ห้าม stash หรือลบเอง
4. ในโฟลเดอร์ local รัน `git fetch` สลับไป branch เดียวกัน แล้วรัน `git pull --ff-only`
5. ตรวจว่า `git rev-parse HEAD` ของทั้งสองฝั่งตรงกันก่อน build
6. build และ test บนเครื่อง local เท่านั้น
7. ถ้าไม่ผ่าน ให้อ่าน error กลับไปแก้ที่ cloud แล้วเริ่มจากข้อ 2 ใหม่ ถ้าติด error เดิมครบ 3 รอบ ให้หยุดแล้วสรุปให้ผู้ใช้

ถ้า session รันอยู่บนเครื่อง local เอง ให้แก้และ build ในโฟลเดอร์นั้นได้เลย แล้ว commit และ push เมื่อเสร็จ

## ถ้าเชื่อมเครื่อง local ไม่ได้

- แจ้งผู้ใช้ให้ตรวจว่าเปิด Claude Desktop อยู่ ไม่ build บนคลาวด์แทนโดยไม่บอก
- push งานขึ้น branch ไว้ก่อน และบอกให้ชัดว่ายังไม่ได้ build

## ข้อห้าม

- ห้ามจบงานโดยมีโค้ดที่ยังไม่ได้ push เพราะไฟล์ที่อยู่แค่บน VM อาจหาย
- ห้าม commit ผลลัพธ์จากการ build, ไฟล์ `.env`, key หรือ token
- ห้ามเปิดอ่านหรือแสดงค่าใน `.env`
- ห้าม force push
- ห้ามอ่านหรือแก้ไฟล์นอกโฟลเดอร์โปรเจกต์บนเครื่อง local ถ้าผู้ใช้ไม่ได้สั่ง

## รายงานเมื่อเสร็จ

บอกชื่อ branch, commit ที่ใช้ build, ผล build และ test
