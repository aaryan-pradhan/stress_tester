const net = require('net');
const fs = require('fs');
const path = require('path');

function runStressTest(userCode, bruteCode, genCode, workDir) {
    return new Promise((resolve, reject) => {
        // 1. Write the code into the Sandbox Directory
        fs.writeFileSync(path.join(workDir, 'user.cpp'), userCode);
        fs.writeFileSync(path.join(workDir, 'brute.cpp'), bruteCode);
        fs.writeFileSync(path.join(workDir, 'gen.cpp'), genCode);

        // Extract "42" from "temp_ticket_42"
        const ticketId = path.basename(workDir).replace('temp_ticket_', '');

        const client = new net.Socket();
        let responseData = "";

        // Give the C engine 30 seconds max (compilation + 100 loops)
        client.setTimeout(30000); 

        client.connect(5000, '127.0.0.1', () => {
            client.write(String(ticketId) + "\n");
        });

        client.on('data', (data) => {
            responseData += data.toString();
        });

        client.on('end', () => {
            resolve(responseData.trim()); 
        });

        client.on('timeout', () => {
            client.destroy();
            reject(new Error("TCP Timeout: Code took too long or Infinite Loop undetected."));
        });

        client.on('error', (err) => {
            reject(new Error(`TCP Error: ${err.message}`));
        });
    });
}

module.exports = { runStressTest };